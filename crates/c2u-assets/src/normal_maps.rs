//! Generate tileable tangent-space normals for Source2Viewer's external PNG textures.

use rayon::prelude::*;
use serde_json::{Value, json};
use std::collections::{HashMap, HashSet};
use std::fs::File;
use std::io::{self, BufReader, BufWriter};
use std::path::{Component, Path};

pub(crate) fn generate(doc: &mut Value, dir: &Path, strength: f32) -> io::Result<()> {
    if strength == 0.0 {
        return Ok(());
    }
    let Some(materials) = doc["materials"].as_array() else {
        return Ok(());
    };
    let mut sources = Vec::new();
    let mut source_slots = HashMap::new();
    let mut replacements = Vec::new();
    for (material_index, material) in materials.iter().enumerate() {
        if material
            .get("normalTexture")
            .is_some_and(|normal| !is_default_normal(doc, normal))
        {
            continue;
        }
        let base = &material["pbrMetallicRoughness"]["baseColorTexture"];
        let Some(texture) = texture_index(base) else {
            continue;
        };
        let Some(uri) = png_uri(doc, texture) else {
            continue;
        };
        let slot = *source_slots.entry(uri).or_insert_with(|| {
            sources.push(uri);
            sources.len() - 1
        });
        let mut normal = json!({});
        if let Some(tex_coord) = base.get("texCoord") {
            normal["texCoord"] = tex_coord.clone();
        }
        if let Some(transform) = base.pointer("/extensions/KHR_texture_transform") {
            normal["extensions"]["KHR_texture_transform"] = transform.clone();
        }
        let sampler = doc["textures"][texture]["sampler"].as_u64();
        replacements.push((material_index, slot, sampler, normal));
    }
    if replacements.is_empty() {
        return Ok(());
    }

    let occupied: HashSet<_> = doc["images"]
        .as_array()
        .into_iter()
        .flatten()
        .filter_map(|image| image["uri"].as_str())
        .map(str::to_ascii_lowercase)
        .collect();
    let mut next = 0;
    let outputs: Vec<_> = sources
        .iter()
        .map(|_| {
            loop {
                let name = format!("c2u_normal_{next}.png");
                next += 1;
                if !occupied.contains(&name) && !dir.join(&name).exists() {
                    break name;
                }
            }
        })
        .collect();
    sources
        .par_iter()
        .zip(&outputs)
        .try_for_each(|(uri, output)| {
            write_normal(&dir.join(uri), &dir.join(output), strength)
                .map_err(|e| io::Error::new(e.kind(), format!("generating normal from {uri}: {e}")))
        })?;

    // Source images may be shared across textures with different samplers.
    let images = doc["images"].as_array_mut().unwrap();
    let first_image = images.len();
    images.extend(outputs.into_iter().map(|uri| json!({"uri": uri})));
    let mut textures = HashMap::new();
    for (material, slot, sampler, mut normal) in replacements {
        let texture = *textures.entry((slot, sampler)).or_insert_with(|| {
            let textures = doc["textures"].as_array_mut().unwrap();
            let index = textures.len();
            let mut texture = json!({"source": first_image + slot});
            if let Some(sampler) = sampler {
                texture["sampler"] = json!(sampler);
            }
            textures.push(texture);
            index
        });
        normal["index"] = json!(texture);
        doc["materials"][material]["normalTexture"] = normal;
    }
    Ok(())
}

pub(crate) fn is_default_normal(doc: &Value, normal: &Value) -> bool {
    texture_index(normal)
        .and_then(|index| texture_image(doc, index))
        .is_some_and(|image| {
            ["name", "uri"].iter().any(|key| {
                image[key].as_str().is_some_and(|name| {
                    name.rsplit(['/', '\\'])
                        .next()
                        .unwrap_or_default()
                        .to_ascii_lowercase()
                        .starts_with("default_normal_tga")
                })
            })
        })
}

pub(crate) fn texture_index(info: &Value) -> Option<usize> {
    usize::try_from(info["index"].as_u64()?).ok()
}

pub(crate) fn texture_image(doc: &Value, texture: usize) -> Option<&Value> {
    let source = usize::try_from(doc["textures"][texture]["source"].as_u64()?).ok()?;
    doc["images"].get(source)
}

pub(crate) fn png_uri(doc: &Value, texture: usize) -> Option<&str> {
    let uri = texture_image(doc, texture)?["uri"].as_str()?;
    let path = Path::new(uri);
    (path
        .extension()
        .is_some_and(|ext| ext.eq_ignore_ascii_case("png"))
        && path
            .components()
            .all(|part| matches!(part, Component::Normal(_))))
    .then_some(uri)
}

pub(crate) fn read_png(
    source: &Path,
    preserve_depth: bool,
) -> io::Result<(png::OutputInfo, Vec<u8>)> {
    let mut decoder = png::Decoder::new(BufReader::new(File::open(source)?));
    decoder.set_transformations(if preserve_depth {
        png::Transformations::EXPAND
    } else {
        png::Transformations::normalize_to_color8()
    });
    let mut reader = decoder.read_info().map_err(io::Error::other)?;
    let size = reader
        .output_buffer_size()
        .ok_or_else(|| io::Error::other("PNG is too large"))?;
    let mut pixels = vec![0; size];
    let frame = reader.next_frame(&mut pixels).map_err(io::Error::other)?;
    pixels.truncate(frame.buffer_size());
    Ok((frame, pixels))
}

pub(crate) fn luminance(frame: &png::OutputInfo, pixels: &[u8]) -> Vec<f32> {
    pixels
        .chunks_exact(frame.color_type.samples())
        .map(|p| match frame.color_type {
            png::ColorType::Rgb | png::ColorType::Rgba => {
                (0.2126 * p[0] as f32 + 0.7152 * p[1] as f32 + 0.0722 * p[2] as f32) / 255.0
            }
            _ => p[0] as f32 / 255.0,
        })
        .collect()
}

fn write_normal(source: &Path, output: &Path, strength: f32) -> io::Result<()> {
    let (frame, pixels) = read_png(source, false)?;
    let luminance = luminance(&frame, &pixels);
    let normals = normals_from_luminance(
        &luminance,
        frame.width as usize,
        frame.height as usize,
        strength,
    );

    // No sRGB metadata: these are linear vector components.
    let mut encoder = png::Encoder::new(
        BufWriter::new(File::create(output)?),
        frame.width,
        frame.height,
    );
    encoder.set_color(png::ColorType::Rgb);
    encoder.set_compression(png::Compression::Fast);
    let mut writer = encoder.write_header().map_err(io::Error::other)?;
    writer
        .write_image_data(&normals)
        .map_err(io::Error::other)?;
    writer.finish().map_err(io::Error::other)
}

pub(crate) fn band_pass(luminance: &[f32], width: usize, height: usize) -> Vec<f32> {
    let mut scratch = vec![0.0; luminance.len()];
    let mut relief = vec![0.0; luminance.len()];
    let mut background = vec![0.0; luminance.len()];

    // Difference of two periodic blurs: suppress single-pixel noise and broad lighting gradients.
    periodic_blur(luminance, &mut scratch, &mut relief, width, height, 1);
    periodic_blur(&relief, &mut scratch, &mut background, width, height, 6);
    for (fine, coarse) in relief.iter_mut().zip(background) {
        *fine -= coarse;
    }

    relief
}

fn normals_from_luminance(
    luminance: &[f32],
    width: usize,
    height: usize,
    strength: f32,
) -> Vec<u8> {
    let relief = band_pass(luminance, width, height);
    let slope_scale = 3.0 * strength as f64;
    let encode = |value: f64| ((value * 0.5 + 0.5) * 255.0).round() as u8;
    let mut normals = Vec::with_capacity(relief.len() * 3);
    for y in 0..height {
        let previous = (y + height - 1) % height * width;
        let next = (y + 1) % height * width;
        let row = &relief[y * width..(y + 1) * width];
        for x in 0..width {
            let left = if x == 0 { width - 1 } else { x - 1 };
            let right = if x + 1 == width { 0 } else { x + 1 };
            let nx = (row[left] - row[right]) as f64 * slope_scale;
            // Image rows run downwards. Tangent-space +Y points up in glTF.
            let ny = (relief[next + x] - relief[previous + x]) as f64 * slope_scale;
            let scale = (1.0 + nx * nx + ny * ny).sqrt().recip();
            normals.extend_from_slice(&[encode(nx * scale), encode(ny * scale), encode(scale)]);
        }
    }
    normals
}

/// Separable circular box filter; sliding windows make each pass linear in pixel count.
fn periodic_blur(
    input: &[f32],
    scratch: &mut [f32],
    output: &mut [f32],
    width: usize,
    height: usize,
    radius: usize,
) {
    let weight = 1.0 / (2 * radius + 1) as f32;
    for (row, smoothed) in input
        .chunks_exact(width)
        .zip(scratch.chunks_exact_mut(width))
    {
        let mut first = (width - radius % width) % width;
        let mut end = first;
        let mut sum = 0.0;
        for _ in 0..(2 * radius + 1) {
            sum += row[end];
            end = (end + 1) % width;
        }
        for value in smoothed {
            *value = sum * weight;
            sum += row[end] - row[first];
            first += 1;
            end += 1;
            if first == width {
                first = 0;
            }
            if end == width {
                end = 0;
            }
        }
    }

    let mut first = (height - radius % height) % height;
    let mut end = first;
    let mut sums = vec![0.0; width];
    for _ in 0..(2 * radius + 1) {
        for (sum, value) in sums
            .iter_mut()
            .zip(&scratch[end * width..(end + 1) * width])
        {
            *sum += value;
        }
        end = (end + 1) % height;
    }
    for row in output.chunks_exact_mut(width) {
        let entering = &scratch[end * width..(end + 1) * width];
        let leaving = &scratch[first * width..(first + 1) * width];
        for x in 0..width {
            row[x] = sums[x] * weight;
            sums[x] += entering[x] - leaving[x];
        }
        first = (first + 1) % height;
        end = (end + 1) % height;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn uniform_color_gives_flat_normals_even_on_tiny_tiles() {
        let normals = normals_from_luminance(&[0.37; 6], 2, 3, 1.0);
        assert!(normals.chunks_exact(3).all(|n| n == [128, 128, 255]));
    }

    #[test]
    fn gradients_wrap_and_green_points_up() {
        let mut luminance = vec![0.0; 16 * 16];
        luminance[..16].fill(1.0);
        let normals = normals_from_luminance(&luminance, 16, 16, 1.0);
        let normal_at = |y: usize| &normals[y * 48..y * 48 + 3];
        assert_eq!(normal_at(1)[0], 128);
        assert!(normal_at(1)[1] < 128);
        assert!(normal_at(15)[1] > 128);
    }
}
