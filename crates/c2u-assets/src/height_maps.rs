//! Put linear height in the alpha of a per-material variant of the glTF ORM texture.

#[cfg(test)]
#[path = "height_maps_tests.rs"]
mod tests;

use crate::normal_integration::{Size, integrate, resample};
use crate::normal_maps::{
    band_pass, is_default_normal, luminance, png_uri, read_png, texture_index,
};
use rayon::prelude::*;
use serde_json::{Value, json};
use std::collections::{HashMap, HashSet};
use std::fs::File;
use std::io::{self, BufWriter};
use std::path::Path;

#[derive(PartialEq)]
struct Mapping {
    tex_coord: u64,
    offset: [f64; 2],
    scale: [f64; 2],
    rotation: f64,
    wrap: [u64; 2],
}

#[derive(Clone, Copy)]
struct Texture<'a> {
    info: &'a Value,
    index: usize,
    sampler: Option<u64>,
    uri: Option<&'a str>,
}

impl<'a> Texture<'a> {
    fn read(doc: &'a Value, info: &'a Value) -> Option<Self> {
        let index = texture_index(info)?;
        let texture = doc["textures"].get(index)?;
        let uri = texture["extensions"]
            .as_object()
            .is_none_or(|ext| ext.is_empty())
            .then(|| png_uri(doc, index))
            .flatten();
        Some(Self {
            info,
            index,
            sampler: texture["sampler"].as_u64(),
            uri,
        })
    }

    fn mapping(self, doc: &Value) -> Mapping {
        let transform = &self.info["extensions"]["KHR_texture_transform"];
        let coord = self.info["texCoord"].as_u64().unwrap_or(0);
        let vector = |key: &str, default: f64| {
            let value = &transform[key];
            [
                value[0].as_f64().unwrap_or(default),
                value[1].as_f64().unwrap_or(default),
            ]
        };
        let sampler = self.sampler.and_then(|i| doc["samplers"].get(i as usize));
        let wrap = |key| sampler.and_then(|s| s[key].as_u64()).unwrap_or(10497);
        Mapping {
            tex_coord: transform["texCoord"].as_u64().unwrap_or(coord),
            offset: vector("offset", 0.0),
            scale: vector("scale", 1.0),
            rotation: transform["rotation"].as_f64().unwrap_or(0.0),
            wrap: [wrap("wrapS"), wrap("wrapT")],
        }
    }
}

#[derive(Clone, Copy, Hash, PartialEq, Eq)]
enum Source<'a> {
    Normal(&'a str),
    Luminance(&'a str),
}

#[derive(Clone, Copy, Hash, PartialEq, Eq)]
struct ImageKey<'a> {
    source: Source<'a>,
    fallback: Option<&'a str>,
    orm_uri: Option<&'a str>,
}

struct Plan<'a> {
    image: ImageKey<'a>,
    mapping: Texture<'a>,
    orm: Option<Texture<'a>>,
    shared_occlusion: bool,
}

fn plan<'a>(doc: &'a Value, material: &'a Value) -> Result<Plan<'a>, &'static str> {
    let pbr = &material["pbrMetallicRoughness"];
    let base = Texture::read(doc, &pbr["baseColorTexture"]);
    let declared_normal = &material["normalTexture"];
    let normal =
        Texture::read(doc, declared_normal).filter(|_| !is_default_normal(doc, declared_normal));
    let available_normal = normal
        .filter(|_| declared_normal["scale"].as_f64().unwrap_or(1.0) != 0.0)
        .and_then(|t| t.uri.map(|uri| (t, Source::Normal(uri))));
    let available_base = base.and_then(|t| t.uri.map(|uri| (t, Source::Luminance(uri))));
    let (mapping, source) = available_normal
        .or(available_base)
        .ok_or("no supported normal or base PNG")?;
    let fallback = match (source, available_base) {
        (Source::Normal(_), Some((_, Source::Luminance(uri)))) => Some(uri),
        _ => None,
    };
    let orm = Texture::read(doc, &pbr["metallicRoughnessTexture"]);
    if pbr.get("metallicRoughnessTexture").is_some()
        && orm.is_none_or(|texture| texture.uri.is_none())
    {
        return Err("metallic-roughness must be backed by a supported PNG to preserve RGB");
    }
    let occlusion = Texture::read(doc, &material["occlusionTexture"]);
    let reference = mapping.mapping(doc);
    for (texture, reason) in [
        (
            base,
            "base color UV mapping or addressing differs from height",
        ),
        (
            normal,
            "normal UV mapping or addressing differs from height",
        ),
        (
            orm,
            "metallic-roughness UV mapping or addressing differs from height",
        ),
        (
            occlusion,
            "occlusion UV mapping or addressing differs from height",
        ),
    ] {
        if texture.is_some_and(|texture| texture.mapping(doc) != reference) {
            return Err(reason);
        }
    }
    if material
        .get("extras")
        .is_some_and(|extras| !extras.is_null() && !extras.is_object())
    {
        return Err("material extras is not a JSON object");
    }
    if !pbr.is_null() && !pbr.is_object() {
        return Err("pbrMetallicRoughness is not a JSON object");
    }
    Ok(Plan {
        image: ImageKey {
            source,
            fallback,
            orm_uri: orm.and_then(|t| t.uri),
        },
        mapping,
        orm,
        shared_occlusion: orm
            .zip(occlusion)
            .is_some_and(|(orm, occlusion)| orm.index == occlusion.index),
    })
}

pub(crate) fn generate(doc: &mut Value, dir: &Path, strength: f32) -> io::Result<String> {
    let Some(materials) = doc["materials"].as_array() else {
        return Ok(String::new());
    };
    if strength == 0.0 {
        return Ok(format!(
            "Height: disabled for all {} materials (normal strength is 0).\n",
            materials.len()
        ));
    }
    let started = std::time::Instant::now();
    let occupied: HashSet<_> = doc["images"]
        .as_array()
        .into_iter()
        .flatten()
        .filter_map(|image| image["uri"].as_str())
        .map(str::to_ascii_lowercase)
        .collect();
    let mut next = 0;
    let mut jobs = Vec::new();
    let mut slots = HashMap::new();
    let mut skipped = Vec::new();
    let mut updates = Vec::new();
    for (index, material) in materials.iter().enumerate() {
        match plan(doc, material) {
            Ok(plan) => {
                let slot = *slots.entry(plan.image).or_insert_with(|| {
                    let name = loop {
                        let name = format!("c2u_height_{next}.png");
                        next += 1;
                        if !occupied.contains(&name) && !dir.join(&name).exists() {
                            break name;
                        }
                    };
                    jobs.push((plan.image, name));
                    jobs.len() - 1
                });
                let mr = plan.orm.map_or_else(
                    || texture_mapping(plan.mapping.info),
                    |orm| orm.info.clone(),
                );
                let sampler = plan.orm.unwrap_or(plan.mapping).sampler;
                let ao = plan
                    .shared_occlusion
                    .then(|| material["occlusionTexture"].clone());
                updates.push((index, slot, sampler, mr, ao));
            }
            Err(reason) => skipped.push((index, reason.to_string())),
        }
    }

    // Bound the amount of simultaneous FFT work and decompressed texture data.
    let workers = std::thread::available_parallelism()
        .map_or(1, |n| n.get())
        .min(4);
    let pool = rayon::ThreadPoolBuilder::new()
        .num_threads(workers)
        .build()
        .map_err(io::Error::other)?;
    let results: Vec<_> = pool.install(|| {
        jobs.par_iter()
            .map(|&(key, ref name)| pack(dir, key, name))
            .collect::<io::Result<_>>()
    })?;

    drop(slots);
    let names: Vec<_> = jobs.into_iter().map(|(_, name)| name).collect();
    let mut images = HashMap::new();
    let mut textures = HashMap::new();
    let mut normals = 0;
    let mut luminance = 0;
    let mut fallbacks = Vec::new();
    for (index, slot, sampler, mut mr, ao) in updates {
        let (source, fallback_reasons) = match &results[slot] {
            Ok(result) => result,
            Err(reason) => {
                skipped.push((index, reason.clone()));
                continue;
            }
        };
        if !fallback_reasons.is_empty() {
            fallbacks.push((index, fallback_reasons));
        }
        match source {
            HeightSource::Normal => normals += 1,
            HeightSource::Luminance => luminance += 1,
        }
        let texture = *textures.entry((slot, sampler)).or_insert_with(|| {
            let image = *images.entry(slot).or_insert_with(|| {
                let images = doc["images"].as_array_mut().unwrap();
                let index = images.len();
                images.push(json!({"uri": names[slot]}));
                index
            });
            let textures = doc["textures"].as_array_mut().unwrap();
            let index = textures.len();
            let mut texture = json!({"source": image});
            if let Some(sampler) = sampler {
                texture["sampler"] = json!(sampler);
            }
            textures.push(texture);
            index
        });
        let material = &mut doc["materials"][index];
        mr["index"] = json!(texture);
        material["pbrMetallicRoughness"]["metallicRoughnessTexture"] = mr;
        if let Some(mut ao) = ao {
            ao["index"] = json!(texture);
            material["occlusionTexture"] = ao;
        }
        material["extras"]["c2uHeight"] = json!(true);
    }
    skipped.sort_unstable_by_key(|&(index, _)| index);
    use std::fmt::Write as _;
    let mut report = format!(
        "Height: {normals} normal integrations, {luminance} luminance band-pass, {} skipped ({:.2}s).\n",
        skipped.len(),
        started.elapsed().as_secs_f64()
    );
    for (index, reason) in skipped {
        let name = doc["materials"][index]["name"].as_str().unwrap_or("");
        writeln!(report, "  skipped material {index} {name:?}: {reason}").unwrap();
    }
    for (index, reasons) in fallbacks {
        let name = doc["materials"][index]["name"].as_str().unwrap_or("");
        writeln!(
            report,
            "  luminance fallback for material {index} {name:?}: {reasons}"
        )
        .unwrap();
    }
    Ok(report)
}

fn texture_mapping(texture_info: &Value) -> Value {
    let mut mapping = json!({});
    if let Some(tex_coord) = texture_info.get("texCoord") {
        mapping["texCoord"] = tex_coord.clone();
    }
    if let Some(transform) = texture_info.pointer("/extensions/KHR_texture_transform") {
        mapping["extensions"]["KHR_texture_transform"] = transform.clone();
    }
    mapping
}

struct Relief {
    size: Size,
    values: Vec<f32>,
    min_peak: f32,
}

fn relief(dir: &Path, source: Source<'_>) -> io::Result<Option<Relief>> {
    let uri = match source {
        Source::Normal(uri) | Source::Luminance(uri) => uri,
    };
    let (frame, pixels) = read_png(&dir.join(uri), false)?;
    let size = Size {
        width: frame.width as usize,
        height: frame.height as usize,
    };
    let (values, min_peak) = match source {
        Source::Luminance(_) => (
            band_pass(&luminance(&frame, &pixels), size.width, size.height),
            0.15,
        ),
        Source::Normal(_) => {
            if !matches!(frame.color_type, png::ColorType::Rgb | png::ColorType::Rgba) {
                return Ok(None);
            }
            let normals = pixels.chunks_exact(frame.color_type.samples());
            let Some(first) = normals.clone().next() else {
                return Ok(None);
            };
            if normals.clone().all(|pixel| pixel[..3] == first[..3]) {
                return Ok(None);
            }
            let mut x_slopes = Vec::with_capacity(size.len());
            let mut y_slopes = Vec::with_capacity(size.len());
            let mut seen_forward = false;
            for pixel in normals {
                let z = (f32::from(pixel[2]) / 127.5 - 1.0).max(0.0);
                seen_forward |= z > 0.0;
                // Glancing normals have unbounded slopes. Cap the denominator to keep them stable.
                let reciprocal_z = z.max(0.2).recip();
                let slope = |channel: u8| (f32::from(channel) / 127.5 - 1.0) * reciprocal_z;
                x_slopes.push(-slope(pixel[0]));
                // glTF's positive normal Y points up, while image rows advance down.
                y_slopes.push(slope(pixel[1]));
            }
            if !seen_forward {
                return Ok(None);
            }
            (integrate(&x_slopes, &y_slopes, size), 2.0)
        }
    };
    Ok(Some(Relief {
        size,
        values,
        min_peak,
    }))
}

fn encode_height(values: &[f32], min_peak: f32) -> Option<Vec<u8>> {
    let mean = (values.iter().map(|&v| f64::from(v)).sum::<f64>() / values.len() as f64) as f32;
    let peak = values.iter().map(|v| (v - mean).abs()).fold(0.0, f32::max);
    if peak < min_peak * 0.02 {
        return None;
    }
    // Keep neutral at 0.5 and avoid stretching noise to the full encoded range.
    let scale = 119.5 / peak.max(min_peak);
    Some(
        values
            .iter()
            .map(|&v| (127.5 + (v - mean) * scale).round() as u8)
            .collect(),
    )
}

struct Orm {
    size: Size,
    color: png::ColorType,
    depth: png::BitDepth,
    pixels: Vec<u8>,
}

impl Orm {
    fn read(dir: &Path, uri: Option<&str>) -> io::Result<Self> {
        if let Some(uri) = uri {
            let (frame, pixels) = read_png(&dir.join(uri), true)?;
            return Ok(Self {
                size: Size {
                    width: frame.width as usize,
                    height: frame.height as usize,
                },
                color: frame.color_type,
                depth: frame.bit_depth,
                pixels,
            });
        }
        // Unsampled glTF metallic and roughness channels use white multipliers.
        Ok(Self {
            size: Size {
                width: 1,
                height: 1,
            },
            color: png::ColorType::Rgb,
            depth: png::BitDepth::Eight,
            pixels: vec![255; 3],
        })
    }

    fn write(&self, path: &Path, size: Size, alpha: Vec<u8>) -> io::Result<()> {
        let bytes = if self.depth == png::BitDepth::Sixteen {
            2
        } else {
            1
        };
        let rgb = matches!(self.color, png::ColorType::Rgb | png::ColorType::Rgba);
        let stride = self.color.samples() * bytes;
        let constant = self.size.len() == 1;
        let pixel_len = 4 * bytes;
        let mut rgba = Vec::with_capacity(size.len() * pixel_len);
        for (i, h) in alpha.into_iter().enumerate() {
            let start = if constant { 0 } else { i * stride };
            if rgb {
                rgba.extend_from_slice(&self.pixels[start..start + 3 * bytes]);
            } else {
                let gray = &self.pixels[start..start + bytes];
                rgba.extend_from_slice(gray);
                rgba.extend_from_slice(gray);
                rgba.extend_from_slice(gray);
            }
            rgba.push(h);
            if bytes == 2 {
                rgba.push(h);
            }
        }
        let mut png = png::Encoder::new(
            BufWriter::new(File::create(path)?),
            size.width as u32,
            size.height as u32,
        );
        png.set_color(png::ColorType::Rgba);
        png.set_depth(self.depth);
        png.set_compression(png::Compression::Fast);
        let mut writer = png.write_header().map_err(io::Error::other)?;
        writer.write_image_data(&rgba).map_err(io::Error::other)?;
        writer.finish().map_err(io::Error::other)
    }
}

enum HeightSource {
    Normal,
    Luminance,
}

fn pack(
    dir: &Path,
    key: ImageKey<'_>,
    output: &str,
) -> io::Result<Result<(HeightSource, String), String>> {
    let orm = match Orm::read(dir, key.orm_uri) {
        Ok(orm) => orm,
        Err(error) => {
            return Ok(Err(format!(
                "could not read ORM {:?}: {error}",
                key.orm_uri
            )));
        }
    };
    let mut reasons = Vec::new();
    for source in [Some(key.source), key.fallback.map(Source::Luminance)]
        .into_iter()
        .flatten()
    {
        match relief(dir, source) {
            Ok(Some(relief)) => {
                let size = if orm.size.len() == 1 {
                    relief.size
                } else {
                    orm.size
                };
                let resized =
                    (size != relief.size).then(|| resample(&relief.values, relief.size, size));
                let values = resized.as_deref().unwrap_or(&relief.values);
                if let Some(alpha) = encode_height(values, relief.min_peak) {
                    orm.write(&dir.join(output), size, alpha)?;
                    let kind = match source {
                        Source::Normal(_) => HeightSource::Normal,
                        Source::Luminance(_) => HeightSource::Luminance,
                    };
                    return Ok(Ok((kind, reasons.join("; "))));
                }
                reasons.push("height has insufficient variation at ORM resolution".into());
            }
            Ok(None) => reasons.push("normal is flat or invalid".into()),
            Err(error) => reasons.push(format!("could not read height source: {error}")),
        }
    }
    Ok(Err(reasons.join("; ")))
}
