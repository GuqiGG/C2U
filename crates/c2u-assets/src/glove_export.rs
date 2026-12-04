//! Replace the default agent gloves with local CS2 skinned meshes and baked paint.
use crate::agent_items::{KeyValues, Token, invalid_items};
use crate::{AssetError, Cs2Install};
use serde_json::{Value, json};
use std::collections::{HashMap, HashSet, hash_map::DefaultHasher};
use std::fs::{self, File, OpenOptions};
use std::hash::{Hash, Hasher};
use std::io::{self, BufReader, BufWriter, Write};
use std::path::{Component, Path, PathBuf};
use std::process::Command;

const VERSION: u32 = 1;
const ITEMS: &str = "scripts/items/items_game.txt";

/// Export a complete variant beside an existing agent export. The boolean is
/// true for a fresh export. Wear is baked, with no demo seed available.
pub fn export_glove_variant(
    cs2: &Cs2Install,
    exporter: &Path,
    agent_gltf: &Path,
    glove_def_index: u32,
    paint_kit: u32,
    wear: f32,
    force: bool,
) -> Result<(PathBuf, bool), AssetError> {
    if !wear.is_finite() || glove_def_index == 0 || paint_kit == 0 {
        return Err(invalid("invalid glove request").into());
    }
    let wear = wear.clamp(0.0, 1.0);
    let vpk = cs2.csgo_dir().join("pak01_dir.vpk");
    let mut hash = DefaultHasher::new();
    VERSION.hash(&mut hash);
    cs2.build_id().hash(&mut hash);
    for path in [&vpk, exporter] {
        fingerprint(path, &mut hash)?;
    }
    let stamp = hash.finish();
    fingerprint(agent_gltf, &mut hash)?;
    let root = parent(agent_gltf)?.join("gloves");
    fs::create_dir_all(&root)?;
    let _agent_lock = lock(&root.join(".export.lock"))?;
    let key = format!(
        "{glove_def_index}_{paint_kit}_{:08x}_{:016x}",
        wear.to_bits(),
        hash.finish()
    );
    let dest = root.join(&key);
    let target = dest.join("agent.gltf");
    if !force && resources_present(&target) {
        return Ok((target, false));
    }

    let sources = crate::default_cache_root()
        .with_file_name("glove-sources")
        .join(format!("{stamp:016x}"));
    fs::create_dir_all(&sources)?;
    let source_lock = lock(&sources.join(".export.lock"))?;
    let items = sources.join(ITEMS);
    if !items.is_file() {
        run(exporter, &vpk, ITEMS, &sources, &[])?;
    }
    let text = fs::read_to_string(items)?;
    let (model, name) = resolve(&text, glove_def_index, paint_kit)?;
    let family = model.rsplit('/').next().unwrap().trim_end_matches(".vmdl");
    let source_model = sources.join(model).with_extension("gltf");
    if !resources_present(&source_model) {
        run(
            exporter,
            &vpk,
            &format!("{model}_c"),
            &sources,
            &["--gltf_export_format", "gltf", "--gltf_textures_adapt"],
        )?;
    }
    let paint = format!("gloves/paints/{name}.vmat");
    let paint_dir = sources.join("paints").join(name);
    let paint_marker = paint_dir.join(".ready");
    if !paint_marker.is_file() {
        fs::create_dir_all(&paint_dir)?;
        run(
            exporter,
            &vpk,
            &format!("{paint}_c"),
            &paint_dir,
            &["--decompile"],
        )?;
        read_fields(&fs::read_to_string(paint_dir.join(&paint))?)?;
        fs::write(&paint_marker, [])?;
    }
    drop(source_lock);
    let stage = root.join(format!(".{key}.tmp"));
    if stage.exists() {
        fs::remove_dir_all(&stage)?;
    }
    fs::create_dir(&stage)?;
    let result = (|| -> Result<(), AssetError> {
        let paint_text = fs::read_to_string(paint_dir.join(&paint))?;
        let fields = read_fields(&paint_text)?;
        if fields.get("shader").copied() != Some("csgo_customglove.vfx") {
            return Err(invalid(format!("unexpected glove shader in {paint}")).into());
        }
        let mask = fields.get("TextureLayerMask").copied().unwrap_or_default();
        if !mask.split('/').any(|part| part == family) {
            return Err(invalid(format!("paint {name} does not match model {family}")).into());
        }
        bake(&fields, &paint_dir, &stage, wear)?;
        merge(
            agent_gltf,
            &source_model,
            &stage,
            family,
            json!({
                "glove_def_index": glove_def_index, "paint_kit": paint_kit, "wear": wear,
                "seed": null, "model": model, "paint": paint, "status": "approximate_offline_bake"
            }),
        )?;
        if dest.exists() {
            let previous = root.join(format!(".{key}.previous"));
            if previous.exists() {
                fs::remove_dir_all(&previous)?;
            }
            fs::rename(&dest, &previous)?;
            if let Err(err) = fs::rename(&stage, &dest) {
                let _ = fs::rename(&previous, &dest);
                return Err(err.into());
            }
            let _ = fs::remove_dir_all(previous);
        } else {
            fs::rename(&stage, &dest)?;
        }
        Ok(())
    })();
    if result.is_err() {
        let _ = fs::remove_dir_all(stage);
    }
    result?;
    Ok((target, true))
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}
fn parent(path: &Path) -> io::Result<&Path> {
    path.parent()
        .ok_or_else(|| invalid("resource has no parent directory"))
}
fn lock(path: &Path) -> io::Result<File> {
    let file = OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(false)
        .open(path)?;
    file.lock()?;
    Ok(file)
}
fn fingerprint(path: &Path, hash: &mut DefaultHasher) -> io::Result<()> {
    let m = fs::metadata(path)?;
    path.hash(hash);
    m.len().hash(hash);
    m.modified()?.hash(hash);
    Ok(())
}
fn run(
    exporter: &Path,
    vpk: &Path,
    filter: &str,
    output: &Path,
    args: &[&str],
) -> Result<(), AssetError> {
    let r = Command::new(exporter)
        .arg("-i")
        .arg(vpk)
        .arg("-f")
        .arg(filter)
        .arg("-o")
        .arg(output)
        .args(args)
        .arg("-q")
        .output()?;
    if !r.status.success() {
        return Err(AssetError::AgentExportFailed {
            resource: filter.to_owned(),
            details: format!("{}: {}", r.status, String::from_utf8_lossy(&r.stderr)),
        });
    }
    Ok(())
}
fn safe_part(word: &str) -> bool {
    !word.is_empty() && word.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_')
}
fn local_path(root: &Path, reference: &str, flat: bool) -> io::Result<PathBuf> {
    let path = Path::new(reference);
    if reference.is_empty()
        || reference
            .bytes()
            .any(|c| matches!(c, 92 | b':' | b'%' | b'?' | b'#'))
        || !path.components().all(|p| matches!(p, Component::Normal(_)))
        || (flat && path.components().count() != 1)
    {
        return Err(invalid(format!("invalid sidecar path {reference:?}")));
    }
    Ok(root.join(path))
}
fn resolve(text: &str, def: u32, kit: u32) -> io::Result<(&str, &str)> {
    let mut kv = KeyValues(text.trim_start_matches('\u{feff}'));
    if kv.entry()? != Some(("items_game", Token::Open)) {
        return Err(invalid_items());
    }
    let (mut model, mut paint) = (None, None);
    while let Some((section, token)) = kv.entry()? {
        let id = match (section, token) {
            ("items", Token::Open) => def,
            ("paint_kits", Token::Open) => kit,
            _ => {
                kv.skip(token)?;
                continue;
            }
        };
        while let Some((key, token)) = kv.entry()? {
            if token != Token::Open || key.parse::<u32>() != Ok(id) {
                kv.skip(token)?;
                continue;
            }
            let (mut name, mut resource, mut prefab) = ("", "", "");
            while let Some((k, value)) = kv.entry()? {
                match (k, value) {
                    ("name", Token::Text(v)) => name = v,
                    ("model_player", Token::Text(v)) => resource = v,
                    ("prefab", Token::Text(v)) => prefab = v,
                    _ => kv.skip(value)?,
                }
            }
            if section == "items" && prefab.split_whitespace().any(|p| p == "hands_paintable") {
                model = Some(resource);
            } else if section == "paint_kits" && safe_part(name) {
                paint = Some(name);
            }
        }
        if model.is_some() && paint.is_some() {
            break;
        }
    }
    let model =
        model.ok_or_else(|| invalid(format!("unknown paintable glove definition {def}")))?;
    let relative = model
        .strip_prefix("agents/models/shared/arms/")
        .ok_or_else(|| invalid(format!("unexpected glove model path {model}")))?;
    let (dir, file) = relative
        .split_once('/')
        .ok_or_else(|| invalid("invalid glove model path"))?;
    if !safe_part(dir) || !dir.starts_with("glove_") || file.strip_suffix(".vmdl") != Some(dir) {
        return Err(invalid(format!("unexpected glove model path {model}")));
    }
    Ok((
        model,
        paint.ok_or_else(|| invalid(format!("unknown paint kit {kit}")))?,
    ))
}
fn read_fields(text: &str) -> io::Result<HashMap<&str, &str>> {
    let mut kv = KeyValues(text.trim_start_matches('\u{feff}'));
    if kv.entry()? != Some(("Layer0", Token::Open)) {
        return Err(invalid("invalid glove paint VMAT"));
    }
    let mut fields = HashMap::new();
    while let Some((key, value)) = kv.entry()? {
        if let Token::Text(value) = value {
            fields.insert(key, value);
        } else {
            kv.skip(value)?;
        }
    }
    Ok(fields)
}

fn array<'a>(j: &'a Value, k: &str) -> io::Result<&'a Vec<Value>> {
    j[k].as_array()
        .ok_or_else(|| invalid(format!("glTF array missing: {k}")))
}
fn array_mut<'a>(j: &'a mut Value, k: &str) -> io::Result<&'a mut Vec<Value>> {
    j[k].as_array_mut()
        .ok_or_else(|| invalid(format!("glTF array missing: {k}")))
}
fn index(v: &Value) -> io::Result<usize> {
    v.as_u64()
        .and_then(|n| usize::try_from(n).ok())
        .ok_or_else(|| invalid("invalid glTF index"))
}
fn at<'a>(j: &'a Value, key: &str, idx: &Value) -> io::Result<&'a Value> {
    array(j, key)?
        .get(index(idx)?)
        .ok_or_else(|| invalid(format!("invalid glTF {key} reference")))
}
fn uri(v: &Value) -> io::Result<&str> {
    v["uri"]
        .as_str()
        .ok_or_else(|| invalid("expected external glTF sidecar"))
}
fn gltf(path: &Path) -> io::Result<Value> {
    serde_json::from_reader(BufReader::new(File::open(path)?)).map_err(io::Error::other)
}
fn resources_present(path: &Path) -> bool {
    let check = || -> io::Result<bool> {
        let j = gltf(path)?;
        for key in ["buffers", "images"] {
            for v in array(&j, key)? {
                let file = local_path(parent(path)?, uri(v)?, true)?;
                let len = fs::metadata(file)?.len();
                if len == 0 || (key == "buffers" && v["byteLength"].as_u64() != Some(len)) {
                    return Ok(false);
                }
            }
        }
        Ok(true)
    };
    check().unwrap_or(false)
}
fn binary(j: &Value, dir: &Path) -> io::Result<Vec<u8>> {
    let [b] = array(j, "buffers")?.as_slice() else {
        return Err(invalid("expected one glTF buffer"));
    };
    let bytes = fs::read(local_path(dir, uri(b)?, true)?)?;
    if b["byteLength"].as_u64() != Some(bytes.len() as u64) {
        return Err(invalid("incorrect glTF buffer length"));
    }
    Ok(bytes)
}
fn mesh(j: &Value, suffix: &str) -> io::Result<(usize, usize)> {
    let n = array(j, "nodes")?
        .iter()
        .find(|n| n["name"].as_str().is_some_and(|s| s.ends_with(suffix)))
        .ok_or_else(|| invalid(format!("glTF mesh node missing: {suffix}")))?;
    if ["translation", "rotation", "scale", "matrix"]
        .iter()
        .any(|k| !n[k].is_null())
    {
        return Err(invalid("unexpected glove mesh node transform"));
    }
    Ok((index(&n["mesh"])?, index(&n["skin"])?))
}
fn joints(j: &Value, skin: usize) -> io::Result<Vec<&str>> {
    array(at(j, "skins", &json!(skin))?, "joints")?
        .iter()
        .map(|i| {
            at(j, "nodes", i)?["name"]
                .as_str()
                .ok_or_else(|| invalid("unnamed joint"))
        })
        .collect()
}
fn byte_offset(v: &Value) -> io::Result<usize> {
    if v["byteOffset"].is_null() {
        Ok(0)
    } else {
        index(&v["byteOffset"])
    }
}
fn accessor_span(j: &Value, id: &Value, elem_size: usize) -> io::Result<std::ops::Range<usize>> {
    let a = at(j, "accessors", id)?;
    let b = at(j, "bufferViews", &a["bufferView"])?;
    let len = index(&a["count"])?
        .checked_mul(elem_size)
        .ok_or_else(|| invalid("bad accessor length"))?;
    let offset = byte_offset(a)?;
    let view_len = index(&b["byteLength"])?;
    if !a["sparse"].is_null()
        || (!b["byteStride"].is_null() && index(&b["byteStride"])? != elem_size)
        || offset.checked_add(len).is_none_or(|end| end > view_len)
    {
        return Err(invalid("invalid or unsupported glTF accessor"));
    }
    let start = byte_offset(b)?
        .checked_add(offset)
        .ok_or_else(|| invalid("glTF offset overflow"))?;
    let end = start
        .checked_add(len)
        .ok_or_else(|| invalid("glTF offset overflow"))?;
    Ok(start..end)
}
fn remap_joints(
    src: &Value,
    bytes: &mut [u8],
    attr: &Value,
    remap: &[Option<u8>],
) -> io::Result<()> {
    for (k, normalized) in [("JOINTS_0", false), ("WEIGHTS_0", true)] {
        let a = at(src, "accessors", &attr[k])?;
        if a["componentType"] != 5121
            || a["type"] != "VEC4"
            || a["normalized"].as_bool().unwrap_or(false) != normalized
        {
            return Err(invalid("unexpected joint or weight encoding"));
        }
    }
    let weights = bytes
        .get(accessor_span(src, &attr["WEIGHTS_0"], 4)?)
        .ok_or_else(|| invalid("weights outside buffer"))?
        .to_vec();
    let slots = bytes
        .get_mut(accessor_span(src, &attr["JOINTS_0"], 4)?)
        .ok_or_else(|| invalid("joints outside buffer"))?;
    if slots.len() != weights.len() {
        return Err(invalid("joint and weight count differ"));
    }
    for (slot, weight) in slots.iter_mut().zip(weights) {
        *slot = if weight == 0 {
            0
        } else {
            remap
                .get(*slot as usize)
                .copied()
                .flatten()
                .ok_or_else(|| invalid("weighted glove bone missing in agent"))?
        };
    }
    Ok(())
}

fn merge(
    agent_path: &Path,
    glove_path: &Path,
    out: &Path,
    family: &str,
    info: Value,
) -> io::Result<()> {
    let mut agent = gltf(agent_path)?;
    let glove = gltf(glove_path)?;
    let mut agent_bytes = binary(&agent, parent(agent_path)?)?;
    let mut glove_bytes = binary(&glove, parent(glove_path)?)?;
    for image in array(&agent, "images")? {
        let file = uri(image)?;
        fs::copy(
            local_path(parent(agent_path)?, file, true)?,
            local_path(out, file, true)?,
        )?;
    }
    let mut copied_materials = HashMap::new();
    let mut remapped = HashSet::new();
    let mut expected_skins = None;
    let accessor_offset = array(&agent, "accessors")?.len();
    for (dest_suffix, source_suffix) in [
        (".thirdperson_default_gloves", ".worldmodel"),
        (".firstperson_default_gloves_arms", ".viewmodel"),
    ] {
        let (agent_mesh, agent_skin) = mesh(&agent, dest_suffix)?;
        let (glove_mesh, glove_skin) = mesh(&glove, source_suffix)?;
        let skins = (agent_skin, glove_skin);
        if expected_skins.replace(skins).is_some_and(|s| s != skins) {
            return Err(invalid("glove nodes use inconsistent skins"));
        }
        let agent_joints = joints(&agent, agent_skin)?;
        let remap: Vec<_> = joints(&glove, glove_skin)?
            .iter()
            .map(|name| {
                agent_joints
                    .iter()
                    .position(|other| other == name)
                    .and_then(|i| u8::try_from(i).ok())
            })
            .collect();
        let primitives = array(at(&glove, "meshes", &json!(glove_mesh))?, "primitives")?;
        let mut replacement = Vec::with_capacity(primitives.len());
        let mut sides = [false; 2];
        for primitive in primitives {
            let material = at(&glove, "materials", &primitive["material"])?;
            let name = material["name"]
                .as_str()
                .ok_or_else(|| invalid("unnamed glove material"))?;
            let side = match name.strip_prefix(family) {
                Some("_left") => Some((0, "left")),
                Some("_right") => Some((1, "right")),
                _ => None,
            };
            if let Some((i, _)) = side {
                sides[i] = true;
            } else if source_suffix != ".viewmodel" || !name.starts_with("bare_arm_") {
                return Err(invalid(format!(
                    "unexpected glove primitive material {name}"
                )));
            }
            let attrs = &primitive["attributes"];
            if remapped.insert(index(&attrs["JOINTS_0"])?) {
                remap_joints(&glove, &mut glove_bytes, attrs, &remap)?;
            }
            let mut p = primitive.clone();
            let material_idx = index(&p["material"])?;
            let dest_material = if let Some(&idx) = copied_materials.get(&material_idx) {
                idx
            } else {
                let new_material = if let Some((_, label)) = side {
                    let color = add_texture(&mut agent, format!("glove_color_{label}.png"))?;
                    let normal = add_texture(&mut agent, "glove_normal.png".into())?;
                    let orm = add_texture(&mut agent, format!("glove_orm_{label}.png"))?;
                    json!({"name":name,"pbrMetallicRoughness":{"baseColorTexture":{"index":color},"metallicRoughnessTexture":{"index":orm}},"normalTexture":{"index":normal},"occlusionTexture":{"index":orm}})
                } else {
                    copy_arm_material(&glove, &mut agent, material, parent(glove_path)?, out)?
                };
                let materials = array_mut(&mut agent, "materials")?;
                let idx = materials.len();
                materials.push(new_material);
                copied_materials.insert(material_idx, idx);
                idx
            };
            p["material"] = json!(dest_material);
            for v in p["attributes"]
                .as_object_mut()
                .ok_or_else(|| invalid("missing attributes"))?
                .values_mut()
            {
                *v = json!(index(v)? + accessor_offset);
            }
            p["indices"] = json!(index(&p["indices"])? + accessor_offset);
            replacement.push(p);
        }
        if sides != [true, true] {
            return Err(invalid("glove mesh is missing a hand"));
        }
        array_mut(&mut agent, "meshes")?
            .get_mut(agent_mesh)
            .ok_or_else(|| invalid("invalid agent mesh"))?["primitives"] = json!(replacement);
    }
    // Keep a single binary buffer for the runtime glTF loader.
    agent_bytes.resize(agent_bytes.len().next_multiple_of(4), 0);
    let start = agent_bytes.len();
    agent_bytes.extend_from_slice(&glove_bytes);
    let view_offset = array(&agent, "bufferViews")?.len();
    for mut v in array(&glove, "bufferViews")?.iter().cloned() {
        v["byteOffset"] = json!(byte_offset(&v)? + start);
        array_mut(&mut agent, "bufferViews")?.push(v);
    }
    for mut a in array(&glove, "accessors")?.iter().cloned() {
        a["bufferView"] = json!(index(&a["bufferView"])? + view_offset);
        array_mut(&mut agent, "accessors")?.push(a);
    }
    agent["buffers"] = json!([{"byteLength": agent_bytes.len(), "uri":"agent.bin"}]);
    agent["asset"]["extras"]["c2u_glove"] = info;
    fs::write(out.join("agent.bin"), agent_bytes)?;
    let mut writer = BufWriter::new(File::create(out.join("agent.gltf"))?);
    serde_json::to_writer(&mut writer, &agent).map_err(io::Error::other)?;
    writer.flush()
}
fn add_texture(j: &mut Value, uri: String) -> io::Result<usize> {
    let images = array_mut(j, "images")?;
    let idx = images
        .iter()
        .position(|im| im["uri"] == uri)
        .unwrap_or_else(|| {
            images.push(json!({"uri": uri}));
            images.len() - 1
        });
    let textures = array_mut(j, "textures")?;
    Ok(textures
        .iter()
        .position(|t| t["source"] == idx)
        .unwrap_or_else(|| {
            textures.push(json!({"source":idx}));
            textures.len() - 1
        }))
}
fn copy_arm_material(
    src: &Value,
    dst: &mut Value,
    source: &Value,
    dir: &Path,
    out: &Path,
) -> io::Result<Value> {
    let mut material = source.clone();
    for path in [
        "/normalTexture",
        "/occlusionTexture",
        "/emissiveTexture",
        "/pbrMetallicRoughness/baseColorTexture",
        "/pbrMetallicRoughness/metallicRoughnessTexture",
    ] {
        if let Some(slot) = material.pointer_mut(path) {
            let texture = at(src, "textures", &slot["index"])?;
            let image = at(src, "images", &texture["source"])?;
            let file = uri(image)?;
            let name = format!("glove_view_{file}");
            fs::copy(local_path(dir, file, true)?, local_path(out, &name, true)?)?;
            slot["index"] = json!(add_texture(dst, name)?);
        }
    }
    Ok(material)
}

struct Image {
    width: usize,
    height: usize,
    rgba: Vec<[u8; 4]>,
}

impl Image {
    fn read(path: &Path) -> io::Result<Self> {
        let mut decoder = png::Decoder::new(BufReader::new(File::open(path)?));
        decoder.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
        let mut reader = decoder.read_info().map_err(io::Error::other)?;
        let size = reader
            .output_buffer_size()
            .ok_or_else(|| invalid("PNG size overflow"))?;
        if size > 128 * 1024 * 1024 {
            return Err(invalid("glove PNG is too large"));
        }
        let mut bytes = vec![0; size];
        let frame = reader.next_frame(&mut bytes).map_err(io::Error::other)?;
        let channels = frame.color_type.samples();
        let rgba = bytes[..frame.buffer_size()]
            .chunks_exact(channels)
            .map(|p| match p {
                [g] => [*g, *g, *g, 255],
                [g, a] => [*g, *g, *g, *a],
                [r, g, b] => [*r, *g, *b, 255],
                [r, g, b, a] => [*r, *g, *b, *a],
                _ => unreachable!(),
            })
            .collect();
        Ok(Self {
            width: frame.width as usize,
            height: frame.height as usize,
            rgba,
        })
    }
    fn sample(&self, u: f32, v: f32) -> [f32; 4] {
        let x = (u.rem_euclid(1.0) * self.width as f32) as usize;
        let y = (v.rem_euclid(1.0) * self.height as f32) as usize;
        self.rgba[y.min(self.height - 1) * self.width + x.min(self.width - 1)]
            .map(|n| n as f32 / 255.0)
    }
}

fn write_rgb(path: &Path, width: usize, height: usize, bytes: &[u8]) -> io::Result<()> {
    let mut enc = png::Encoder::new(
        BufWriter::new(File::create(path)?),
        width as u32,
        height as u32,
    );
    enc.set_color(png::ColorType::Rgb);
    enc.set_compression(png::Compression::Fast);
    let mut writer = enc.write_header().map_err(io::Error::other)?;
    writer.write_image_data(bytes).map_err(io::Error::other)?;
    writer.finish().map_err(io::Error::other)
}

fn vector<const N: usize>(raw: Option<&&str>, default: [f32; N]) -> [f32; N] {
    let Some(text) = raw else {
        return default;
    };
    let mut values = default;
    for (dest, item) in values
        .iter_mut()
        .zip(text.trim_matches(['[', ']']).split_whitespace())
    {
        if let Ok(v) = item.parse::<f32>()
            && v.is_finite()
        {
            *dest = v;
        }
    }
    values
}
fn scalar(fields: &HashMap<&str, &str>, key: &str, default: f32) -> f32 {
    fields
        .get(key)
        .and_then(|s| s.parse::<f32>().ok())
        .filter(|v| v.is_finite())
        .unwrap_or(default)
}
fn byte(x: f32) -> u8 {
    (255.0 * x.clamp(0.0, 1.0)).round() as u8
}
fn mix(a: f32, b: f32, t: f32) -> f32 {
    a + (b - a) * t
}

fn bake(fields: &HashMap<&str, &str>, dir: &Path, out: &Path, wear: f32) -> io::Result<()> {
    let texture_path = |key: &str| -> io::Result<PathBuf> {
        let value = fields
            .get(key)
            .ok_or_else(|| invalid(format!("glove paint missing {key}")))?;
        if !value.ends_with(".png") {
            return Err(invalid(format!("unexpected {key} texture format")));
        }
        local_path(dir, value, false)
    };
    let texture = |key: &str| Image::read(&texture_path(key)?);
    let mask = texture("TextureLayerMask")?;
    let surface = texture("TextureSurfaceProperties")?;
    let normal = texture_path("TextureNormal")?;
    fs::copy(normal, out.join("glove_normal.png"))?;
    let pattern = (scalar(fields, "F_PATTERN", 0.0) != 0.0)
        .then(|| texture("TexturePattern"))
        .transpose()?;
    let layers = |prefix: &str| -> io::Result<Vec<Option<Image>>> {
        (1..=4)
            .map(|n| {
                let key = format!("{prefix}{n}");
                fields
                    .contains_key(key.as_str())
                    .then(|| texture(key.as_str()))
                    .transpose()
            })
            .collect()
    };
    let details = layers("TextureDetail")?;
    let grunge = layers("TextureGrunge")?;
    let palette: [[f32; 3]; 8] = std::array::from_fn(|i| {
        vector(
            fields.get(format!("g_vColorTint{}", i + 1).as_str()),
            [0.5; 3],
        )
    });
    let param4 = |prefix: &str, default| -> [f32; 4] {
        std::array::from_fn(|i| scalar(fields, &format!("{prefix}{}", i + 1), default))
    };
    let detail_scale = param4("g_fDetailScale", 3.0);
    let roughness_scale = param4("g_fDetailRoughnessBrightness", 1.0);
    let metalness = param4("g_fDetailMetalness", 0.0);
    let wear_bleach = param4("g_fWearBleaching", 0.5);
    let damage_brightness = param4("g_fDamageBrightness", 0.0);
    let pattern_mode = scalar(fields, "g_nPatternMode", 0.0) as u32;
    let pattern_replace =
        scalar(fields, "g_nPatternReplaceIndex", 1.0).clamp(1.0, 8.0) as usize - 1;
    let pattern_palette = vector(fields.get("g_vPatternPaletteIndices"), [1., 2., 3., 4.]);
    let pattern_scale = scalar(fields, "g_fPatternTexCoordScale", 1.0);
    let pattern_offset = vector(fields.get("g_fPatternTexCoordOffset"), [0., 0.]);
    let (sin, cos) = scalar(fields, "g_fPatternTexCoordRotation", 0.0)
        .to_radians()
        .sin_cos();
    let flip = scalar(fields, "g_bFlipFixup", 0.0) != 0.0;
    let grunge_scale = scalar(fields, "g_fGrungeTexCoordScale", 2.5);
    let wear = wear.powf(scalar(fields, "g_fWearExponent", 0.7).clamp(0.15, 4.0));
    let width = mask.width.min(1024);
    let height = mask.height.min(1024);
    // Native shader parity is not required by glTF. Use its indexed mask, textile maps,
    // and kit palette to bake PBR textures at a fixed pattern origin (no recorded seed).
    for (side, label) in ["left", "right"].into_iter().enumerate() {
        let mut color = Vec::with_capacity(width * height * 3);
        let mut orm = Vec::with_capacity(width * height * 3);
        for y in 0..height {
            for x in 0..width {
                let u = (x as f32 + 0.5) / width as f32;
                let v = (y as f32 + 0.5) / height as f32;
                let [mr, mg, mb, alpha] = mask.sample(u, v);
                let layer = [1.0 - mr.max(mg).max(mb), mr, mg, mb]
                    .iter()
                    .enumerate()
                    .max_by(|(_, a), (_, b)| a.total_cmp(b))
                    .map_or(0, |(i, _)| i);
                // Palette entries occupy evenly spaced encoded alpha levels (~18,49,...226).
                let palette_idx = ((alpha * 255.0 - 18.0) / 30.0).round().clamp(0.0, 7.0) as usize;
                let mut tint = palette[palette_idx];
                if let Some(pattern) = &pattern
                    && palette_idx == pattern_replace
                {
                    let pu = if flip && side == 1 { 1.0 - u } else { u } - 0.5;
                    let pv = v - 0.5;
                    let p = pattern.sample(
                        (pu * cos - pv * sin) * pattern_scale + 0.5 + pattern_offset[0],
                        (pu * sin + pv * cos) * pattern_scale + 0.5 + pattern_offset[1],
                    );
                    if pattern_mode == 2 {
                        tint = [p[0], p[1], p[2]];
                    } else {
                        let ids = pattern_palette.map(|i| i.clamp(1., 8.) as usize - 1);
                        let sum = (p[0] + p[1] + p[2]).max(1.0);
                        for (i, c) in tint.iter_mut().enumerate() {
                            *c = (palette[ids[0]][i] * (sum - p[0] - p[1] - p[2])
                                + palette[ids[1]][i] * p[0]
                                + palette[ids[2]][i] * p[1]
                                + palette[ids[3]][i] * p[2])
                                / sum;
                        }
                    }
                }
                let [rough, ao, cavity, _] = surface.sample(u, v);
                let detail = details[layer].as_ref().map_or(0.5, |d| {
                    d.sample(u * detail_scale[layer], v * detail_scale[layer])[0]
                });
                let dirt = grunge[layer]
                    .as_ref()
                    .map_or(0.5, |g| g.sample(u * grunge_scale, v * grunge_scale)[0]);
                let damage = (wear * (0.15 + 0.65 * cavity + 0.25 * dirt) - 0.1).clamp(0.0, 0.9);
                let gray = tint[0] * 0.21 + tint[1] * 0.72 + tint[2] * 0.07;
                let brightness = (0.8 + detail * 0.38) * (0.87 + ao * 0.13);
                color.extend(tint.map(|c| {
                    byte(
                        mix(c, gray + 0.09, (damage * wear_bleach[layer]).clamp(0., 0.8))
                            * brightness
                            * (1.0 + damage * damage_brightness[layer] * 0.25),
                    )
                }));
                orm.extend([
                    byte(ao),
                    byte(
                        (0.4 + 0.45 * rough * roughness_scale[layer] + damage * 0.18)
                            .clamp(0.18, 0.99),
                    ),
                    byte(metalness[layer]),
                ]);
            }
        }
        write_rgb(
            &out.join(format!("glove_color_{label}.png")),
            width,
            height,
            &color,
        )?;
        write_rgb(
            &out.join(format!("glove_orm_{label}.png")),
            width,
            height,
            &orm,
        )?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn local_fixture_gloves() {
        // Optional local integration test: set paths to existing agent exports, the
        // installed CS2 folder, and Source2Viewer. CI does not need proprietary assets.
        let Some(cs2) = std::env::var_os("C2U_TEST_GLOVE_CS2") else {
            return;
        };
        let cs2 = Cs2Install { root: cs2.into() };
        let exporter = PathBuf::from(std::env::var_os("C2U_TEST_GLOVE_EXPORTER").unwrap());
        let ct = PathBuf::from(std::env::var_os("C2U_TEST_GLOVE_CT").unwrap());
        let t = PathBuf::from(std::env::var_os("C2U_TEST_GLOVE_T").unwrap());
        let mut sport_colors = Vec::new();
        for (agent, def, kit, wear, counts) in [
            (&t, 5030, 10038, 0.1984853, [1843, 6794]),
            (&t, 5030, 10038, 0.1384001, [1843, 6794]),
            (&ct, 5034, 10033, 0.1297975, [3219, 10294]),
            (&ct, 5034, 10063, 0.1591706, [3219, 10294]),
            (&t, 5034, 10068, 0.1463888, [3219, 10294]),
            (&t, 5034, 10034, 0.1347466, [3219, 10294]),
            (&t, 5031, 10042, 0.0610174, [1273, 4766]),
        ] {
            let (path, _) = export_glove_variant(&cs2, &exporter, agent, def, kit, wear, false)
                .unwrap_or_else(|error| panic!("{def}/{kit}: {error}"));
            assert_eq!(
                export_glove_variant(&cs2, &exporter, agent, def, kit, wear, false).unwrap(),
                (path.clone(), false)
            );
            let base = gltf(agent).unwrap();
            let variant = gltf(&path).unwrap();
            assert_eq!(base["nodes"], variant["nodes"]);
            assert_eq!(base["skins"], variant["skins"]);
            for (suffix, count) in [
                ".thirdperson_default_gloves",
                ".firstperson_default_gloves_arms",
            ]
            .into_iter()
            .zip(counts)
            {
                let (mesh_idx, _) = mesh(&variant, suffix).unwrap();
                let primitives = variant["meshes"][mesh_idx]["primitives"]
                    .as_array()
                    .unwrap();
                assert_eq!(
                    primitives.len(),
                    if suffix.starts_with(".third") { 2 } else { 3 }
                );
                for p in primitives {
                    assert_eq!(
                        at(&variant, "accessors", &p["attributes"]["POSITION"]).unwrap()["count"],
                        count
                    );
                }
            }
            assert!(resources_present(&path));
            if def == 5030 {
                sport_colors.push(fs::read(path.with_file_name("glove_color_left.png")).unwrap());
            }
            println!("{def}/{kit} wear={wear} → {}", path.display());
        }
        assert_ne!(sport_colors[0], sport_colors[1]);
    }
}
