//! Offline paint composition for a subset of the csgo_customweapon material styles.

use crate::agent_items::{KeyValues, Token};
use crate::weapon_export::{Vpk, WeaponSkin, invalid_data, local_path};
use rayon::prelude::*;
use serde_json::Value;
use std::collections::BTreeMap;
use std::fs;
use std::io::{self, BufReader, BufWriter};
use std::path::Path;

#[path = "weapon_position.rs"]
mod weapon_position;
use weapon_position::PositionMap;

#[derive(Default)]
pub(crate) struct PaintKit<'a> {
    pub name: &'a str,
    pub legacy: bool,
    style: u32,
    min_wear: Option<f32>,
    max_wear: Option<f32>,
    material: &'a str,
}

impl<'a> PaintKit<'a> {
    pub fn parse(kv: &mut KeyValues<'a>) -> io::Result<Self> {
        let mut kit = Self::default();
        while let Some((key, token)) = kv.entry()? {
            match (key, token) {
                ("name", Token::Text(value)) => kit.name = value,
                ("style", Token::Text(value)) => kit.style = value.parse().unwrap_or_default(),
                ("use_legacy_model", Token::Text("1")) => kit.legacy = true,
                ("wear_remap_min", Token::Text(value)) => kit.min_wear = value.parse().ok(),
                ("wear_remap_max", Token::Text(value)) => kit.max_wear = value.parse().ok(),
                ("vmt_path", Token::Text(value)) => kit.material = value,
                _ => kv.skip(token)?,
            }
        }
        Ok(kit)
    }

    pub fn validate(&self, skin: WeaponSkin) -> io::Result<()> {
        if self.name.is_empty()
            || !self
                .name
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b"_-".contains(&b))
        {
            return Err(invalid_data("missing or invalid paint kit name"));
        }
        if !matches!(self.style, 1..=3 | 5..=9) {
            return Err(invalid_data(format!(
                "paint style {} ({}) is unsupported",
                self.style, self.name
            )));
        }
        if !skin.wear.is_finite()
            || !(0.0..=1.0).contains(&skin.wear)
            || self.min_wear.is_some_and(|min| skin.wear + 0.00001 < min)
            || self.max_wear.is_some_and(|max| skin.wear - 0.00001 > max)
        {
            return Err(invalid_data(format!(
                "wear {} outside local paint kit range",
                skin.wear
            )));
        }
        Ok(())
    }
}

pub(crate) fn bake(
    vpk: &Vpk<'_>,
    kit: &PaintKit<'_>,
    skin: WeaponSkin,
    model: &str,
    paint_name: &str,
    gltf: &Path,
    work: &Path,
) -> io::Result<Vec<String>> {
    let paint_resource = if kit.material.ends_with(".vmat") {
        format!("{}_c", kit.material)
    } else {
        format!(
            "materials/models/weapons/customization/paints/vmats/{}.vmat_c",
            kit.name
        )
    };
    let composite = find_composite(vpk, kit.legacy, model, paint_name)?;
    if !vpk.listed.contains(&paint_resource) {
        return Err(invalid_data(format!(
            "missing local paint material {paint_resource}"
        )));
    }
    let paint_text = fs::read_to_string(vpk.material(&paint_resource, work)?)?;
    let model_text = fs::read_to_string(vpk.material(&composite, work)?)?;
    let paint = Material::read(&paint_text)?;
    let inputs = Material::read(&model_text)?;
    let expected_style = (kit.style - 1).to_string();
    if paint.get("shader") != "csgo_customweapon.vfx"
        || paint.get("F_PAINT_STYLE") != expected_style
    {
        return Err(invalid_data(format!(
            "unrecognized paint shader/style in {paint_resource}"
        )));
    }
    let triplanar = matches!(kit.style, 3 | 6);
    // items_game style 5 (shader style 4) is Anodized Multicolored.
    let anodized_multi = kit.style == 5;
    let normal_override = paint.get("F_OVERRIDE_NORMAL") == "1";
    let mut limitations = vec!["offline_wear_and_seed".into()];
    if paint.number("g_flPearlescentScale", 0.0) != 0.0 {
        limitations.push("pearlescence_unavailable".into());
    }
    if paint.get("F_GLITTER") == "1" {
        limitations.push("glitter_unavailable".into());
    }
    if triplanar {
        limitations.push("offline_triplanar_filter_and_transform".into());
        if paint.get("F_SPRAYPAINT_HALFTONE") == "1" || paint.get("bSpraypaintHalftone") == "1" {
            return Err(invalid_data("three-plane halftone paint is unsupported"));
        }
    }
    let primary = inputs.get("MaterialLayerReference_1");
    if !primary.ends_with(".vmat") {
        return Err(invalid_data(
            "weapon composite has no original-material reference",
        ));
    }
    let root = gltf
        .parent()
        .ok_or_else(|| invalid_data("missing glTF parent"))?;
    let mut doc: Value = serde_json::from_slice(&fs::read(gltf)?).map_err(io::Error::other)?;
    let index = doc["materials"]
        .as_array()
        .into_iter()
        .flatten()
        .position(|mat| mat["extras"]["vmat"]["Name"].as_str() == Some(primary))
        .ok_or_else(|| {
            invalid_data(format!(
                "weapon mesh does not use composite material {primary}"
            ))
        })?;
    let material = &doc["materials"][index];
    let color = gltf_image(
        root,
        &doc,
        &material["pbrMetallicRoughness"]["baseColorTexture"],
    )?;
    let orm = gltf_image(
        root,
        &doc,
        &material["pbrMetallicRoughness"]["metallicRoughnessTexture"],
    )?;
    let normal = if normal_override {
        Some(paint.texture(work, "TextureNormal")?)
    } else {
        None
    };
    if material["normalTexture"]["index"].as_u64().is_none() {
        return Err(invalid_data("paintable weapon material has no normal map"));
    }
    let masks = inputs.texture(work, "TextureMasks1")?;
    let cavity = if inputs.get("F_SEPARATE_CHANNEL_INPUTS") == "1" {
        Cavity::Separated(
            inputs.texture(work, "TextureCavity1")?,
            inputs.texture(work, "TextureNoPaint1")?,
        )
    } else {
        let field = "TextureAmbientOcclusion1";
        let texture = if paint
            .get(field)
            .starts_with("materials/models/weapons/customization/")
        {
            paint.texture(work, field)?
        } else {
            inputs.texture(work, field)?
        };
        Cavity::Packed(texture)
    };
    let pattern = if kit.style == 1 {
        None
    } else {
        Some(paint.texture(work, "TexturePattern")?)
    };
    let projection = if triplanar {
        let position = inputs.get("TexturePosition1");
        if !position.ends_with(".exr") {
            return Err(invalid_data(
                "three-plane paint requires the original position EXR",
            ));
        }
        Some((
            PositionMap::read(&local_path(work, position)?)?,
            inputs.texture(work, "TextureSurface1")?,
        ))
    } else {
        None
    };
    let wear_texture = paint.optional_texture(work, "TextureWear")?;
    let grunge = paint.optional_texture(work, "TextureGrunge")?;
    let paint_rough = paint.number("g_flPaintRoughness", 0.5);
    let paint_metal = paint.number("g_flPaintMetalness", 0.0);
    let brightness = paint.number("g_flColorBrightness", 1.0);
    let palette = ["g_vColor0", "g_vColor1", "g_vColor2", "g_vColor3"].map(|key| paint.vector(key));
    if kit.style != 7 && palette[0][3] == 0.0 {
        return Err(invalid_data("paint material has no palette"));
    }
    let random = seed_parameters(skin.seed);
    let random_pattern = matches!(kit.style, 2 | 3 | 5 | 6 | 8);
    let tr = Transform::new(
        &paint,
        "Pattern",
        if random_pattern { random[0] } else { [0.0; 3] },
        if random_pattern && paint.get("g_bIgnoreWeaponSizeScale") != "1" {
            if triplanar {
                inputs.number("g_flWeaponLength1", 32.0) / 32.0
            } else {
                inputs.number("g_flUvScale1", 1.0)
            }
        } else {
            1.0
        },
    );
    let wear_softness = paint.number("g_fWearSoftness", 0.03);
    let color_adjustment = paint.number("g_nColorAdjustmentMode", 0.0);
    let metalness_palette = paint.vector_or("g_vPaintMetalness", [paint_metal; 4]);
    let durability = paint.vector_or("g_vPaintDurability", [1.0; 4]);
    let roughness_palette = paint.vector_or("g_vPaintRoughness", [paint_rough; 4]);
    let wear_tr = Transform::new(&paint, "Wear", random[1], 1.0);
    let grunge_tr = Transform::new(&paint, "Grunge", random[2], 1.0);
    let mut painted = color.pixels.clone();
    let mut packed = vec![[0; 4]; painted.len()];
    let width = color.width as usize;
    painted
        .par_iter_mut()
        .zip(&mut packed)
        .enumerate()
        .for_each(|(i, (rgb, new_orm))| {
            let center = if triplanar || anodized_multi {
                0.5
            } else {
                0.0
            };
            let uv = [
                ((i % width) as f32 + center) / color.width as f32,
                ((i / width) as f32 + center) / color.height as f32,
            ];
            let [metal_mask, mask2, mask3, _] = masks.nearest(uv).map(unit);
            let [edge, ao, blocked] = cavity.sample(uv);
            let wear = skin.wear;
            let wear_noise = wear_texture
                .as_ref()
                .map_or(0.0, |tex| unit(tex.nearest(wear_tr.uv(uv))[0]));
            let grunge = grunge
                .as_ref()
                .map_or([1.0; 4], |tex| tex.nearest(grunge_tr.uv(uv)).map(unit));
            let grime = grunge.map(|g| blend(1.0, g, (1.0 - edge).powi(4) * 0.25 + 0.75 * wear));
            let [r, g, b, alpha] =
                pattern
                    .as_ref()
                    .map_or([0.0, 0.0, 0.0, 1.0], |tex| match &projection {
                        Some((position, surface)) => sample_planes(tex, &tr, position, surface, uv),
                        None if anodized_multi => tex.bilinear(tr.uv(uv), tr.wrap),
                        None => tex.nearest(tr.uv(uv)).map(unit),
                    });
            let alpha_wear = smoothstep(0.0, 0.5, alpha);
            let alpha_band = smoothstep(0.5, 0.6, alpha) * smoothstep(1.0, 0.9, alpha);
            let wear_amount =
                |no_paint| (no_paint + wear_noise * edge) * (wear * 6.0 + 1.0) + alpha_band;
            let worn = |amount, softness| smoothstep(0.58 - softness, 0.68 + softness, amount);
            let base = orm.nearest(uv);
            let (paint_color, exposure, rough, metal) = match kit.style {
                5 | 6 => {
                    let weights = [r, g, b, mask2, mask3];
                    let resistance = paint_layers(durability, weights);
                    let wear_input = (blocked + wear_noise * edge) * (wear * 6.0 + 1.0);
                    let amount =
                        (wear_input + if anodized_multi { alpha_band } else { 0.0 }) * resistance;
                    let reveal = worn(amount, wear_softness * resistance);
                    let exposure = (1.0 - metal_mask).max(reveal);
                    let abrasion = smoothstep(0.0, 0.01, reveal) * (1.0 - alpha_band) * metal_mask;
                    let tint = blend(brightness, 1.0, abrasion);
                    let color_weights = if anodized_multi {
                        [r * metal_mask, g * metal_mask, b * metal_mask, mask2, mask3]
                    } else {
                        weights
                    };
                    let color = std::array::from_fn(|c| {
                        let authored = paint_layers(palette.map(|entry| entry[c]), color_weights);
                        let substrate = srgb_to_linear(unit(rgb[c]));
                        let rubbed = blend(
                            blend(substrate, authored, metal_mask),
                            [0.38, 0.37, 0.35][c],
                            abrasion,
                        );
                        ((rubbed * tint).clamp(0.0, 1.0) * tint).clamp(0.0, 1.0)
                            * blend(grime[c], 1.0, abrasion)
                    });
                    // Below mid-alpha, the pattern controls the surface roughness.
                    // Higher masks and exposed substrate favor the authored roughness.
                    let coating_roughness = if anodized_multi && alpha < 0.5 {
                        let pattern_roughness = (1.0 - alpha * 2.0).powi(2) * 0.85 + 0.15;
                        blend(
                            pattern_roughness,
                            paint_rough,
                            mask2.max(mask3).max(exposure),
                        )
                    } else {
                        paint_rough
                    };
                    let roughness = blend(coating_roughness, 0.35, abrasion)
                        + (1.0 - luminance([grime[0], grime[1], grime[2]])) * 0.2;
                    (
                        color,
                        exposure,
                        blend(roughness, unit(base[1]), exposure),
                        blend(metal_mask, unit(base[2]), exposure),
                    )
                }
                8 | 9 => {
                    let gunsmith = kit.style == 9;
                    let metallic = if gunsmith { metal_mask } else { 1.0 };
                    let amount = wear_amount(blocked.min(1.0 - metal_mask)) * alpha_wear;
                    let worn = if metal_mask > 0.99 {
                        amount.clamp(0.0, 1.0)
                    } else {
                        worn(amount, wear_softness * alpha_wear)
                    };
                    let exposure = if gunsmith {
                        worn * (1.0 - metal_mask)
                    } else {
                        1.0 - metal_mask
                    };
                    let polished = smoothstep(0.10, 0.20, wear_noise * ao * edge * edge * wear);
                    let patina = smoothstep(
                        0.0,
                        0.15,
                        (edge * ao - wear * 0.1).clamp(0.0, 1.0)
                            - grunge[0] * grunge[1] * grunge[2] * 0.23
                            + 0.08,
                    );
                    let brightness = blend(1.0, brightness, metal_mask.max(color_adjustment));
                    let pattern_rgb = [r, g, b].map(|v| srgb_to_linear(v) * brightness);
                    let paint_color = std::array::from_fn(|c| {
                        let tint = blend(
                            blend(palette[1][c], palette[3][c], wear.sqrt()),
                            blend(palette[1][c], palette[2][c], wear),
                            patina,
                        );
                        blend(
                            pattern_rgb[c],
                            blend(
                                tint * pattern_rgb[c],
                                palette[0][c] * luminance(pattern_rgb),
                                polished,
                            ),
                            metallic,
                        )
                    });
                    let alpha_rough = if alpha >= 0.5 {
                        paint_rough
                    } else {
                        (1.0 - alpha * 2.0).powi(2) * 0.85 + 0.15
                    };
                    let metal_rough = if gunsmith {
                        blend(paint_rough, alpha_rough, metal_mask)
                    } else {
                        paint_rough
                    };
                    let roughness = metal_rough * blend(1.0, 0.9, polished)
                        + ((1.0 - luminance([grime[0], grime[1], grime[2]])) * 0.05
                            + (1.0 - patina) * 0.15
                            + (1.0 - grime[3]) * 0.15)
                            * wear;
                    let oxidized = blend(
                        blend(
                            1.0,
                            (patina * grime[3] * luminance([grime[0], grime[1], grime[2]])).sqrt(),
                            wear,
                        ),
                        1.0,
                        polished,
                    );
                    let metal = if gunsmith {
                        blend(
                            blend(paint_metal, unit(base[2]), worn),
                            oxidized,
                            metal_mask,
                        )
                    } else {
                        blend(unit(base[2]), oxidized, metal_mask)
                    };
                    let rough_blend = if gunsmith {
                        if metal_mask > 0.99 { 1.0 } else { 1.0 - worn }
                    } else if blocked < 0.996 {
                        metal_mask
                    } else {
                        0.0
                    };
                    (
                        paint_color,
                        exposure,
                        blend(unit(base[1]), roughness, rough_blend),
                        metal,
                    )
                }
                7 => {
                    let exposure = worn(
                        wear_amount(blocked) * alpha_wear,
                        wear_softness * alpha_wear,
                    );
                    let roughness = paint_rough + (1.0 - grime[3]) * wear * wear * 0.5;
                    (
                        [r, g, b].map(|v| srgb_to_linear(v) * brightness),
                        exposure,
                        blend(roughness, unit(base[1]), exposure),
                        blend(paint_metal, unit(base[2]), exposure),
                    )
                }
                _ => {
                    let [mask2, mask3] = if kit.style == 3 {
                        [0.0; 2]
                    } else {
                        [mask2, mask3]
                    };
                    let weights = [r, g, b, mask2, mask3];
                    let resistance = paint_layers(durability, weights);
                    let amount = if kit.style == 3 {
                        (blocked + wear_noise * edge) * (wear * 6.0 + 1.0) * resistance
                    } else {
                        wear_amount(blocked) * alpha_wear.max((mask2 + mask3).min(1.0)) * resistance
                    };
                    let softness = wear_softness * resistance;
                    let exposure = worn(amount, softness);
                    let fade = |v, hi, lo| v * smoothstep(hi + softness, lo - softness, amount);
                    let a = 0.56 - 0.06 * wear;
                    let b_end = 0.54 - 0.12 * wear;
                    let weights = [
                        fade(r, 0.58, a),
                        fade(g, a, b_end),
                        fade(b, b_end, 0.52 - 0.18 * wear),
                        mask2,
                        mask3,
                    ];
                    let paint_color = std::array::from_fn(|c| {
                        paint_layers(palette.map(|entry| entry[c]), weights) * brightness
                    });
                    let rough = paint_layers(roughness_palette, weights)
                        + (1.0 - grime[3]) * wear * wear * 0.5;
                    (
                        paint_color,
                        exposure,
                        blend(rough, unit(base[1]), exposure),
                        blend(
                            paint_layers(metalness_palette, weights),
                            unit(base[2]),
                            exposure,
                        ),
                    )
                }
            };
            for c in 0..3 {
                let lit = if matches!(kit.style, 5 | 6) {
                    paint_color[c]
                } else {
                    paint_color[c] * grime[c]
                };
                rgb[c] = byte(linear_to_srgb(blend(
                    lit.clamp(0.0, 1.0),
                    srgb_to_linear(unit(rgb[c])),
                    exposure,
                )));
            }
            *new_orm = [base[0], byte(rough), byte(metal), base[3]];
        });
    write_png(
        &root.join("c2u_skin_color.png"),
        color.width,
        color.height,
        &painted,
    )?;
    write_png(
        &root.join("c2u_skin_orm.png"),
        color.width,
        color.height,
        &packed,
    )?;
    let normal_index = if let Some(normal) = normal {
        write_png(
            &root.join("c2u_skin_normal.png"),
            normal.width,
            normal.height,
            &normal.pixels,
        )?;
        Some(add_texture(&mut doc, "c2u_skin_normal.png")?)
    } else {
        None
    };
    let color_index = add_texture(&mut doc, "c2u_skin_color.png")?;
    let orm_index = add_texture(&mut doc, "c2u_skin_orm.png")?;
    let mat = &mut doc["materials"][index];
    if let Some(normal_index) = normal_index {
        mat["normalTexture"]["index"] = normal_index.into();
    }
    mat["pbrMetallicRoughness"]["baseColorTexture"]["index"] = color_index.into();
    let original_orm_index =
        mat["pbrMetallicRoughness"]["metallicRoughnessTexture"]["index"].clone();
    mat["pbrMetallicRoughness"]["metallicRoughnessTexture"]["index"] = orm_index.into();
    if mat["occlusionTexture"]["index"] == original_orm_index {
        mat["occlusionTexture"]["index"] = orm_index.into();
    }
    fs::write(gltf, serde_json::to_vec(&doc).map_err(io::Error::other)?)?;
    Ok(limitations)
}

fn find_composite(
    vpk: &Vpk<'_>,
    legacy: bool,
    model: &str,
    paint_name: &str,
) -> io::Result<String> {
    let path = format!(
        "materials/models/weapons/customization/{paint_name}/{paint_name}_composite_inputs.vmat_c"
    );
    if legacy && vpk.listed.contains(&path) {
        return Ok(path);
    }
    // Some models, including the Bowie knife, store their only composite
    // beside the model even when it is used by the legacy body. The caller
    // verifies that its original-material reference is present on that mesh.
    let (parent, file) = model
        .rsplit_once('/')
        .ok_or_else(|| invalid_data("weapon model has no resource directory"))?;
    let prefix = format!("{parent}/materials/composite_inputs/");
    let basename = file
        .strip_suffix(".vmdl_c")
        .ok_or_else(|| invalid_data("invalid weapon model suffix"))?;
    let exact = format!("{prefix}{basename}_composite_inputs.vmat_c");
    let found = vpk.listed.get(&exact).or_else(|| {
        let mut matches = vpk
            .listed
            .range(prefix.clone()..)
            .take_while(|path| path.starts_with(&prefix))
            .filter(|path| path.ends_with("_composite_inputs.vmat_c"));
        matches.next().filter(|_| matches.next().is_none())
    });
    found
        .cloned()
        .ok_or_else(|| invalid_data("no unambiguous local weapon paint composite input"))
}

struct Material<'a>(BTreeMap<&'a str, &'a str>);

impl<'a> Material<'a> {
    fn read(text: &'a str) -> io::Result<Self> {
        let mut kv = KeyValues(text.trim_start_matches('﻿'));
        if kv.entry()? != Some(("Layer0", Token::Open)) {
            return Err(invalid_data("expected Source2Viewer Layer0 material"));
        }
        let mut values = BTreeMap::new();
        while let Some((key, value)) = kv.entry()? {
            match (key, value) {
                ("MaterialLayers", Token::Open) => {
                    while let Some((key, value)) = kv.entry()? {
                        match value {
                            Token::Text(text) => {
                                values.insert(key, text);
                            }
                            _ => kv.skip(value)?,
                        }
                    }
                }
                (_, Token::Text(text)) => {
                    values.insert(key, text);
                }
                _ => kv.skip(value)?,
            }
        }
        Ok(Self(values))
    }

    fn get(&self, key: &str) -> &str {
        self.0.get(key).copied().unwrap_or_default()
    }

    fn number(&self, key: &str, default: f32) -> f32 {
        self.get(key)
            .parse::<f32>()
            .ok()
            .filter(|n| n.is_finite())
            .unwrap_or(default)
    }

    fn vector(&self, key: &str) -> [f32; 4] {
        let mut result = [0.0; 4];
        for (target, value) in result.iter_mut().zip(
            self.get(key)
                .trim_matches(['[', ']'])
                .split_ascii_whitespace(),
        ) {
            *target = value
                .parse::<f32>()
                .ok()
                .filter(|n| n.is_finite())
                .unwrap_or_default();
        }
        result
    }

    fn vector_or(&self, key: &str, fallback: [f32; 4]) -> [f32; 4] {
        if self.get(key).is_empty() {
            fallback
        } else {
            self.vector(key)
        }
    }

    fn texture(&self, root: &Path, key: &str) -> io::Result<Image> {
        self.optional_texture(root, key)?
            .ok_or_else(|| invalid_data(format!("missing paint input {key}")))
    }

    fn optional_texture(&self, root: &Path, key: &str) -> io::Result<Option<Image>> {
        let reference = self.get(key);
        if !reference.ends_with(".png") {
            return Ok(None);
        }
        read_png(&local_path(root, reference)?).map(Some)
    }
}

struct Transform {
    scale: f32,
    offset: [f32; 2],
    sin: f32,
    cos: f32,
    wrap: [bool; 2],
}

impl Transform {
    fn new(mat: &Material<'_>, name: &str, jitter: [f32; 3], model_scale: f32) -> Self {
        let offset = mat.vector(&format!("g_v{name}TexCoordOffset"));
        let rotation = mat.number(&format!("g_fl{name}TexCoordRotation"), 0.0) + jitter[2];
        let (sin, cos) = rotation.to_radians().sin_cos();
        Self {
            scale: mat.number(&format!("g_fl{name}TexCoordScale"), 1.0) * model_scale,
            offset: [offset[0] + jitter[0], offset[1] + jitter[1]],
            sin,
            cos,
            wrap: ["Horizontal", "Vertical"]
                .map(|axis| mat.get(&format!("g_n{name}Texture{axis}Sampling")) != "1"),
        }
    }

    fn uv(&self, uv: [f32; 2]) -> [f32; 2] {
        let [x, y] = uv.map(|v| (v - 0.5) * self.scale);
        let transformed = [x * self.cos - y * self.sin, x * self.sin + y * self.cos];
        std::array::from_fn(|c| {
            let value = transformed[c] + self.offset[c] + 0.5;
            if self.wrap[c] {
                value.rem_euclid(1.0)
            } else {
                value.clamp(0.0, 1.0)
            }
        })
    }
}

fn sample_planes(
    pattern: &Image,
    transform: &Transform,
    position: &PositionMap,
    surface: &Image,
    uv: [f32; 2],
) -> [f32; 4] {
    // The original shader uses a 17-tap position filter, then doubles the
    // sampled position. Bilinear CPU sampling approximates that filter.
    let [x, y, z] = position.sample(uv).map(|value| 2.0 * value);
    let normal = surface.bilinear(uv, [false; 2]).map(|c| c * 2.0 - 1.0);
    let length = (normal[0].powi(2) + normal[1].powi(2) + normal[2].powi(2))
        .sqrt()
        .max(0.0001);
    let wy = (normal[1].abs() / length).powi(7);
    let wz = (normal[2].abs() / length).powi(7);
    let [a, b, c] =
        [[y, z], [x, z], [y, x]].map(|plane| pattern.bilinear(transform.uv(plane), transform.wrap));
    // Match the shader's sequential plane interpolation.
    std::array::from_fn(|channel| blend(blend(a[channel], b[channel], wy), c[channel], wz))
}

fn seed_parameters(seed: u32) -> [[f32; 3]; 3] {
    let mut state = seed ^ 0x793f_049d;
    let mut random = || {
        state = state.wrapping_mul(1664525).wrapping_add(1013904223);
        (state >> 8) as f32 / 16777216.0
    };
    std::array::from_fn(|_| [random(), random(), random() * 360.0])
}

fn luminance([r, g, b]: [f32; 3]) -> f32 {
    r * 0.2125 + g * 0.7154 + b * 0.0721
}

fn paint_layers([a, b, c, d]: [f32; 4], [r, g, blue, mask2, mask3]: [f32; 5]) -> f32 {
    blend(
        blend(blend(blend(blend(a, b, r), c, g), d, blue), c, mask2),
        d,
        mask3,
    )
}

fn smoothstep(min: f32, max: f32, value: f32) -> f32 {
    let t = ((value - min) / (max - min)).clamp(0.0, 1.0);
    t * t * (3.0 - 2.0 * t)
}

fn blend(low: f32, high: f32, weight: f32) -> f32 {
    low + (high - low) * weight
}
fn unit(value: u8) -> f32 {
    f32::from(value) / 255.0
}
fn byte(value: f32) -> u8 {
    (value.clamp(0.0, 1.0) * 255.0).round() as u8
}

fn srgb_to_linear(value: f32) -> f32 {
    if value < 0.04045 {
        value / 12.92
    } else {
        ((value + 0.055) / 1.055).powf(2.4)
    }
}

fn linear_to_srgb(value: f32) -> f32 {
    if value < 0.0031308 {
        value * 12.92
    } else {
        value.powf(1.0 / 2.4) * 1.055 - 0.055
    }
}

enum Cavity {
    Separated(Image, Image),
    Packed(Image),
}

impl Cavity {
    fn sample(&self, uv: [f32; 2]) -> [f32; 3] {
        match self {
            Self::Separated(cavity, no_paint) => [
                unit(cavity.nearest(uv)[0]),
                1.0,
                unit(no_paint.nearest(uv)[0]),
            ],
            Self::Packed(texture) => {
                let [cavity, ao, _, no_paint] = texture.nearest(uv).map(unit);
                [cavity, ao, no_paint]
            }
        }
    }
}

struct Image {
    width: u32,
    height: u32,
    pixels: Vec<[u8; 4]>,
}

impl Image {
    fn bilinear(&self, uv: [f32; 2], wrap: [bool; 2]) -> [f32; 4] {
        let axis = |u: f32, extent: u32, wrap: bool| {
            let p = u * extent as f32 - 0.5;
            let index = p.floor() as i32;
            let bound = |i: i32| {
                (if wrap {
                    i.rem_euclid(extent as i32)
                } else {
                    i.clamp(0, extent as i32 - 1)
                }) as usize
            };
            (bound(index), bound(index + 1), p - p.floor())
        };
        let (x0, x1, tx) = axis(uv[0], self.width, wrap[0]);
        let (y0, y1, ty) = axis(uv[1], self.height, wrap[1]);
        let pixel = |x: usize, y: usize| self.pixels[y * self.width as usize + x].map(unit);
        let [a, b, c, d] = [pixel(x0, y0), pixel(x1, y0), pixel(x0, y1), pixel(x1, y1)];
        std::array::from_fn(|k| blend(blend(a[k], b[k], tx), blend(c[k], d[k], tx), ty))
    }

    fn nearest(&self, [u, v]: [f32; 2]) -> [u8; 4] {
        let x = ((u * self.width as f32) as u32).min(self.width - 1);
        let y = ((v * self.height as f32) as u32).min(self.height - 1);
        self.pixels[y as usize * self.width as usize + x as usize]
    }
}

fn read_png(path: &Path) -> io::Result<Image> {
    let mut decoder = png::Decoder::new(BufReader::new(fs::File::open(path)?));
    decoder.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
    let io_other = |e| io::Error::other(e);
    let mut reader = decoder.read_info().map_err(io_other)?;
    let mut buffer = vec![
        0;
        reader
            .output_buffer_size()
            .ok_or_else(|| invalid_data("oversized PNG"))?
    ];
    let image = reader.next_frame(&mut buffer).map_err(io_other)?;
    let pixels = match image.color_type {
        png::ColorType::Grayscale => buffer[..image.buffer_size()]
            .iter()
            .map(|&l| [l, l, l, 255])
            .collect(),
        png::ColorType::GrayscaleAlpha => buffer[..image.buffer_size()]
            .chunks_exact(2)
            .map(|c| [c[0], c[0], c[0], c[1]])
            .collect(),
        png::ColorType::Rgb => buffer[..image.buffer_size()]
            .chunks_exact(3)
            .map(|c| [c[0], c[1], c[2], 255])
            .collect(),
        png::ColorType::Rgba => buffer[..image.buffer_size()]
            .chunks_exact(4)
            .map(|c| [c[0], c[1], c[2], c[3]])
            .collect(),
        png::ColorType::Indexed => return Err(invalid_data("indexed PNG was not expanded")),
    };
    Ok(Image {
        width: image.width,
        height: image.height,
        pixels,
    })
}

fn write_png(path: &Path, width: u32, height: u32, pixels: &[[u8; 4]]) -> io::Result<()> {
    let mut encoder = png::Encoder::new(BufWriter::new(fs::File::create(path)?), width, height);
    encoder.set_color(png::ColorType::Rgba);
    encoder.set_depth(png::BitDepth::Eight);
    let mut writer = encoder.write_header().map_err(io::Error::other)?;
    writer
        .write_image_data(pixels.as_flattened())
        .map_err(io::Error::other)?;
    writer.finish().map_err(io::Error::other)
}

fn gltf_image(root: &Path, doc: &Value, reference: &Value) -> io::Result<Image> {
    let index = reference["index"]
        .as_u64()
        .ok_or_else(|| invalid_data("weapon material lacks a required PBR texture"))?
        as usize;
    let image = doc["textures"][index]["source"]
        .as_u64()
        .ok_or_else(|| invalid_data("glTF texture lacks an image"))? as usize;
    let path = doc["images"][image]["uri"]
        .as_str()
        .ok_or_else(|| invalid_data("paint requires external glTF texture images"))?;
    read_png(&local_path(root, path)?)
}

fn add_texture(doc: &mut Value, uri: &str) -> io::Result<usize> {
    let images = doc["images"]
        .as_array_mut()
        .ok_or_else(|| invalid_data("glTF lacks images"))?;
    let source = images.len();
    images.push(serde_json::json!({ "uri": uri }));
    let textures = doc["textures"]
        .as_array_mut()
        .ok_or_else(|| invalid_data("glTF lacks textures"))?;
    let index = textures.len();
    textures.push(serde_json::json!({ "source": source }));
    Ok(index)
}
