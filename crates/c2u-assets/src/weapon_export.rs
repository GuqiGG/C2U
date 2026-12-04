//! Cache original weapon geometry and materials from the installed CS2 VPK.

use crate::agent_items::{KeyValues, Token, invalid_items, read_items_game};
use crate::weapon_skin::{self, PaintKit};
use crate::{AssetError, Cs2Install, default_agent_cache_root};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::UNIX_EPOCH;

const MANIFEST_VERSION: u32 = 1;
const EXPORT_VERSION: u32 = 2;

#[derive(Debug, Clone, Copy)]
pub struct WeaponSkin {
    pub paint_kit: u32,
    pub wear: f32,
    pub seed: u32,
}

impl WeaponSkin {
    pub fn key(self) -> String {
        format!(
            "{}_{:08x}_{}",
            self.paint_kit,
            self.wear.to_bits(),
            self.seed
        )
    }
}

#[derive(Debug, Clone)]
pub struct WeaponRequest {
    pub name: String,
    pub skin: Option<WeaponSkin>,
}

#[derive(Debug)]
pub struct WeaponExportReport {
    pub exported: usize,
    pub reused: usize,
    pub skipped: Vec<String>,
    pub manifest: PathBuf,
}

#[derive(Default, Serialize, Deserialize)]
struct Manifest {
    version: u32,
    stamp: String,
    weapons: BTreeMap<String, WeaponVariants>,
}

#[derive(Default, Serialize, Deserialize)]
struct WeaponVariants {
    #[serde(skip_serializing_if = "Option::is_none")]
    default: Option<Variant>,
    skins: BTreeMap<String, Variant>,
}

#[derive(Serialize, Deserialize)]
struct Variant {
    gltf: String,
    source: String,
    source_kind: String,
    #[serde(flatten, skip_serializing_if = "Option::is_none")]
    paint: Option<PaintRecord>,
}

#[derive(Serialize, Deserialize)]
struct PaintRecord {
    paint_kit: u32,
    paint_name: String,
    wear: f32,
    seed: u32,
    status: String,
    #[serde(default)]
    limitations: Vec<String>,
}

#[derive(Default)]
struct ModelFields<'a> {
    name: &'a str,
    prefab: &'a str,
    view: &'a str,
    player: &'a str,
    world: &'a str,
    paint_name: &'a str,
}

struct Model<'a> {
    source: String,
    first_person: bool,
    paint_name: &'a str,
}

/// The local weapon cache, `%LOCALAPPDATA%/C2U/weapons` on Windows.
pub fn default_weapon_cache_root() -> PathBuf {
    crate::default_cache_root().with_file_name("weapons")
}

/// Export defaults for the requested weapons, or every local weapon when requests is empty.
/// Missing weapons and unsupported skin instances are reported without publishing skin entries.
pub fn export_weapons(
    cs2: &Cs2Install,
    exporter: &Path,
    cache_root: &Path,
    requests: &[WeaponRequest],
    force: bool,
) -> Result<WeaponExportReport, AssetError> {
    let vpk = cs2.csgo_dir().join("pak01_dir.vpk");
    let stamp = cache_stamp(cs2, &vpk, exporter)?;
    let items = read_items_game(cs2, exporter, &default_agent_cache_root())?;
    let (models, paints) = read_schema(&items)?;
    let listed = list_resources(exporter, &vpk)?;
    let resolved = resolve_models(&models, &listed);
    fs::create_dir_all(cache_root)?;
    let lock = fs::OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(false)
        .open(cache_root.join(".weapons.lock"))?;
    lock.lock()?;
    let manifest_path = cache_root.join("manifest.json");
    let mut manifest = fs::read(&manifest_path)
        .ok()
        .and_then(|bytes| serde_json::from_slice::<Manifest>(&bytes).ok())
        .filter(|m| m.version == MANIFEST_VERSION && m.stamp == stamp)
        .unwrap_or_else(|| Manifest {
            version: MANIFEST_VERSION,
            stamp,
            ..Manifest::default()
        });
    let mut report = WeaponExportReport {
        exported: 0,
        reused: 0,
        skipped: Vec::new(),
        manifest: manifest_path,
    };
    let mut pending: BTreeMap<String, BTreeMap<String, WeaponSkin>> = BTreeMap::new();
    if requests.is_empty() {
        pending.extend(
            models
                .1
                .keys()
                .filter(|name| has_weapon_model(name, &models))
                .map(|name| ((*name).to_owned(), BTreeMap::new())),
        );
    }
    for request in requests {
        let name = canonical_name(&request.name);
        if name.is_empty() {
            continue;
        }
        let skins = pending.entry(name).or_default();
        if let Some(skin) = request.skin.filter(|skin| skin.paint_kit != 0) {
            skins.insert(skin.key(), skin);
        }
    }
    let source = Vpk {
        exporter,
        path: &vpk,
        listed: &listed,
    };
    for (name, skins) in pending {
        let Some(model) = resolved.get(name.as_str()) else {
            report
                .skipped
                .push(format!("{name}: no local weapon model"));
            continue;
        };
        let variants = manifest.weapons.entry(name.clone()).or_default();
        let target = ExportTarget {
            source: &source,
            cache_root,
            name: &name,
            model,
            force,
        };
        update_variant(&target, "default", None, &mut variants.default, &mut report);
        for (key, skin) in skins {
            let Some(kit) = paints.get(&skin.paint_kit) else {
                report.skipped.push(format!(
                    "{name}/{key}: paint kit absent from local items_game"
                ));
                variants.skins.remove(&key);
                continue;
            };
            let mut slot = variants.skins.remove(&key);
            update_variant(&target, &key, Some((skin, kit)), &mut slot, &mut report);
            if let Some(variant) = slot {
                variants.skins.insert(key, variant);
            }
        }
    }
    manifest
        .weapons
        .retain(|_, variants| variants.default.is_some() || !variants.skins.is_empty());
    let manifest_tmp = cache_root.join(".manifest.json.tmp");
    fs::write(
        &manifest_tmp,
        serde_json::to_vec_pretty(&manifest).map_err(io::Error::other)?,
    )?;
    fs::rename(manifest_tmp, &report.manifest)?;
    Ok(report)
}

struct ExportTarget<'a> {
    source: &'a Vpk<'a>,
    cache_root: &'a Path,
    name: &'a str,
    model: &'a Model<'a>,
    force: bool,
}

type Finish<'a> = (WeaponSkin, &'a PaintKit<'a>);

fn update_variant(
    target: &ExportTarget<'_>,
    key: &str,
    finish: Option<Finish<'_>>,
    slot: &mut Option<Variant>,
    report: &mut WeaponExportReport,
) {
    if !target.force
        && slot
            .as_ref()
            .is_some_and(|entry| validate_gltf(&target.cache_root.join(&entry.gltf)).is_ok())
    {
        report.reused += 1;
        return;
    }
    match target.export(key, finish) {
        Ok(variant) => {
            *slot = Some(variant);
            report.exported += 1;
        }
        Err(error) => {
            if slot
                .as_ref()
                .is_some_and(|entry| validate_gltf(&target.cache_root.join(&entry.gltf)).is_err())
            {
                *slot = None;
            }
            report
                .skipped
                .push(format!("{}/{key}: {error}", target.name));
        }
    }
}

impl ExportTarget<'_> {
    fn export(&self, key: &str, finish: Option<Finish<'_>>) -> io::Result<Variant> {
        if let Some((skin, kit)) = finish {
            kit.validate(skin)?;
            let icon = format!(
                "panorama/images/econ/default_generated/weapon_{}_{}_light_png.vtex_c",
                self.name, kit.name
            );
            if !self.source.listed.contains(&icon) {
                return Err(invalid_data(
                    "no local inventory association for this weapon and paint kit",
                ));
            }
        }
        let parent = self.cache_root.join(self.name);
        let stage = parent.join(format!(".{key}.partial"));
        if stage.exists() {
            fs::remove_dir_all(&stage)?;
        }
        fs::create_dir_all(&stage)?;
        let staged = self.export_staged(&stage, key, finish);
        let variant = match staged {
            Ok(result) => result,
            Err(error) => {
                let _ = fs::remove_dir_all(&stage);
                return Err(error);
            }
        };
        let destination = parent.join(key);
        let previous = parent.join(format!(".{key}.previous"));
        if previous.exists() {
            if destination.exists() {
                fs::remove_dir_all(&previous)?;
            } else {
                fs::rename(&previous, &destination)?;
            }
        }
        let had_previous = destination.exists();
        if had_previous {
            fs::rename(&destination, &previous)?;
        }
        if let Err(error) = fs::rename(stage, &destination) {
            if had_previous {
                let _ = fs::rename(&previous, &destination);
            }
            return Err(error);
        }
        if had_previous {
            let _ = fs::remove_dir_all(previous);
        }
        Ok(variant)
    }

    fn export_staged(
        &self,
        stage: &Path,
        key: &str,
        finish: Option<Finish<'_>>,
    ) -> io::Result<Variant> {
        let legacy = finish.is_some_and(|(_, kit)| kit.legacy);
        let model_path = stage.join("weapon.gltf");
        self.source.model(&self.model.source, &model_path, legacy)?;
        let paint = if let Some((skin, kit)) = finish {
            let material_stage = stage.join("paint-inputs");
            fs::create_dir(&material_stage)?;
            let limitations = weapon_skin::bake(
                self.source,
                kit,
                skin,
                &self.model.source,
                self.model.paint_name,
                &model_path,
                &material_stage,
            )?;
            fs::remove_dir_all(material_stage)?;
            Some(PaintRecord {
                paint_kit: skin.paint_kit,
                paint_name: kit.name.into(),
                wear: skin.wear,
                seed: skin.seed,
                status: "approximate".into(),
                limitations,
            })
        } else {
            None
        };
        validate_gltf(&model_path)?;

        Ok(Variant {
            gltf: format!("{}/{key}/weapon.gltf", self.name),
            source: self.model.source.clone(),
            source_kind: if self.model.first_person {
                "view_model"
            } else {
                "shared_model"
            }
            .into(),
            paint,
        })
    }
}

pub(crate) struct Vpk<'a> {
    exporter: &'a Path,
    path: &'a Path,
    pub listed: &'a BTreeSet<String>,
}

impl Vpk<'_> {
    fn command(&self) -> Command {
        let mut command = Command::new(self.exporter);
        command.arg("-i").arg(self.path);
        command
    }

    fn model(&self, resource: &str, path: &Path, legacy: bool) -> io::Result<()> {
        let run = |mesh: Option<&str>| {
            let mut command = self.command();
            command.args(["-f", resource, "-o"]).arg(path).args([
                "--gltf_export_format",
                "gltf",
                "--gltf_textures_adapt",
            ]);
            if let Some(mesh) = mesh {
                command.args(["--gltf_mesh_list", mesh]);
            }
            command.output()
        };
        let mesh = if legacy { "body_legacy" } else { "body_hd" };
        let first = run(Some(mesh))?;
        if first.status.success() && validate_gltf(path).is_ok() {
            return Ok(());
        }
        let output = run(None)?;
        if !output.status.success() || !path.is_file() {
            return Err(command_error(resource, &output));
        }
        let doc = validate_gltf(path)?;
        let has = |tag| {
            doc["meshes"].as_array().into_iter().flatten().any(|mesh| {
                mesh["name"]
                    .as_str()
                    .is_some_and(|name| name.ends_with(tag))
            })
        };
        if has("body_hd") && (legacy || has("body_legacy")) {
            return Err(invalid_data(format!(
                "Source2Viewer did not export the requested {mesh} mesh"
            )));
        }
        Ok(())
    }

    pub fn material(&self, resource: &str, dir: &Path) -> io::Result<PathBuf> {
        let output = self
            .command()
            .args(["-f", resource, "-d", "-o"])
            .arg(dir)
            .output()?;
        let path = dir.join(
            resource
                .strip_suffix("_c")
                .ok_or_else(|| invalid_data("invalid material path"))?,
        );
        if !output.status.success() || !path.is_file() {
            return Err(command_error(resource, &output));
        }
        Ok(path)
    }
}

fn list_resources(exporter: &Path, vpk: &Path) -> io::Result<BTreeSet<String>> {
    let output = Command::new(exporter).arg("-i").arg(vpk).args([
        "-l", "-e", "vmdl_c,vmat_c,vtex_c", "-f",
        "*.vmdl_c,*composite_inputs.vmat_c,materials/models/weapons/customization/paints/*,panorama/images/econ/default_generated/weapon_*_light_png.vtex_c",
    ]).output()?;
    if !output.status.success() {
        return Err(command_error("VPK resource list", &output));
    }
    let listed: BTreeSet<_> = String::from_utf8_lossy(&output.stdout)
        .lines()
        .filter_map(|line| line.split_once(" CRC:").map(|(path, _)| path.to_owned()))
        .collect();
    if listed.is_empty() {
        return Err(invalid_data("empty Source2Viewer resource list"));
    }
    Ok(listed)
}

fn command_error(resource: &str, output: &std::process::Output) -> io::Error {
    let stdout = String::from_utf8_lossy(&output.stdout);
    let stderr = String::from_utf8_lossy(&output.stderr);
    let tail = stdout
        .lines()
        .rev()
        .take(5)
        .collect::<Vec<_>>()
        .into_iter()
        .rev()
        .collect::<Vec<_>>()
        .join(
            "
",
        );
    let diagnostic = if tail.is_empty() {
        stderr.trim()
    } else {
        &tail
    };
    io::Error::other(format!(
        "Source2Viewer {resource} ({}): {diagnostic}",
        output.status
    ))
}

fn cache_stamp(cs2: &Cs2Install, vpk: &Path, exporter: &Path) -> io::Result<String> {
    let identify = |path: &Path| -> io::Result<String> {
        let md = fs::metadata(path)?;
        let modified = md
            .modified()
            .ok()
            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
            .map_or(0, |d| d.as_nanos());
        Ok(format!(
            "{}:{}:{modified}",
            path.canonicalize()?.display(),
            md.len()
        ))
    };
    Ok(format!(
        "{EXPORT_VERSION}|{}|{}|{}",
        cs2.build_id().unwrap_or_default(),
        identify(vpk)?,
        identify(exporter)?
    ))
}

pub(crate) fn invalid_data(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

pub(crate) fn local_path(root: &Path, path: &str) -> io::Result<PathBuf> {
    if path.is_empty()
        || path.split('/').any(|part| {
            part.is_empty()
                || part == "."
                || part == ".."
                || !part
                    .bytes()
                    .all(|ch| ch.is_ascii_alphanumeric() || b"_.-%".contains(&ch))
        })
    {
        return Err(invalid_data(format!(
            "invalid local resource path {path:?}"
        )));
    }
    Ok(root.join(path))
}

fn validate_gltf(path: &Path) -> io::Result<Value> {
    let doc: Value = serde_json::from_slice(&fs::read(path)?).map_err(io::Error::other)?;
    if doc["meshes"]
        .as_array()
        .is_none_or(|meshes| meshes.is_empty())
        || doc["scenes"]
            .as_array()
            .is_none_or(|scenes| scenes.is_empty())
    {
        return Err(invalid_data("weapon glTF has no renderable mesh"));
    }
    let root = path
        .parent()
        .ok_or_else(|| invalid_data("glTF has no parent directory"))?;
    for uri in ["images", "buffers"]
        .into_iter()
        .flat_map(|key| doc[key].as_array().into_iter().flatten())
        .filter_map(|item| item["uri"].as_str())
    {
        if !uri.starts_with("data:") && !local_path(root, uri)?.is_file() {
            return Err(invalid_data(format!("missing glTF dependency {uri}")));
        }
    }
    Ok(doc)
}

pub(crate) fn canonical_name(name: &str) -> String {
    let lower = name.trim().to_ascii_lowercase();
    let name = lower.strip_prefix("weapon_").unwrap_or(&lower);
    match name {
        "ak-47" => "ak47",
        "usp-s" => "usp_silencer",
        "m4a1-s" => "m4a1_silencer",
        "m4a4" => "m4a1",
        "p2000" => "hkp2000",
        "glock-18" | "glock18" => "glock",
        "sg 553" | "sg553" => "sg556",
        "desert eagle" => "deagle",
        "dual berettas" => "elite",
        "cz75-auto" => "cz75a",
        "r8 revolver" => "revolver",
        "pp-bizon" => "bizon",
        "galil ar" => "galilar",
        "zeus x27" => "taser",
        "five-seven" => "fiveseven",
        "tec-9" => "tec9",
        "mac-10" => "mac10",
        "mp5-sd" => "mp5sd",
        "ump-45" => "ump45",
        "ssg 08" => "ssg08",
        "mag-7" => "mag7",
        "sawed-off" => "sawedoff",
        "scar-20" => "scar20",
        "g3sg1" => "g3sg1",
        "high explosive grenade" | "he grenade" => "hegrenade",
        "smoke grenade" => "smokegrenade",
        "decoy grenade" => "decoy",
        "incendiary grenade" => "incgrenade",
        "c4 explosive" => "c4",
        "bayonet" => "bayonet",
        "classic knife" => "knife_css",
        "flip knife" => "knife_flip",
        "gut knife" => "knife_gut",
        "karambit" => "knife_karambit",
        "m9 bayonet" => "knife_m9_bayonet",
        "huntsman knife" => "knife_tactical",
        "falchion knife" => "knife_falchion",
        "bowie knife" => "knife_survival_bowie",
        "butterfly knife" => "knife_butterfly",
        "shadow daggers" => "knife_push",
        "paracord knife" => "knife_cord",
        "survival knife" => "knife_canis",
        "ursus knife" => "knife_ursus",
        "navaja knife" => "knife_gypsy_jackknife",
        "nomad knife" => "knife_outdoor",
        "stiletto knife" => "knife_stiletto",
        "talon knife" => "knife_widowmaker",
        "skeleton knife" => "knife_skeleton",
        "kukri knife" => "knife_kukri",
        "knife_t" => "knife_t",
        "" | "none" | "unknown" | "world" => "",
        _ => name,
    }
    .to_owned()
}

type SchemaModels<'a> = (
    BTreeMap<&'a str, ModelFields<'a>>,
    BTreeMap<&'a str, ModelFields<'a>>,
);

fn read_schema(text: &str) -> io::Result<(SchemaModels<'_>, BTreeMap<u32, PaintKit<'_>>)> {
    let mut kv = KeyValues(text.trim_start_matches('﻿'));
    if kv.entry()? != Some(("items_game", Token::Open)) {
        return Err(invalid_items());
    }
    let mut models = SchemaModels::default();
    let mut paints = BTreeMap::new();
    while let Some((section, value)) = kv.entry()? {
        if value != Token::Open || !matches!(section, "prefabs" | "items" | "paint_kits") {
            kv.skip(value)?;
            continue;
        }
        while let Some((id, value)) = kv.entry()? {
            if value != Token::Open {
                kv.skip(value)?;
                continue;
            }
            if section == "paint_kits" {
                if let Ok(id) = id.parse() {
                    paints.insert(id, PaintKit::parse(&mut kv)?);
                } else {
                    kv.skip(value)?;
                }
                continue;
            }
            let fields = model_fields(&mut kv)?;
            if section == "prefabs" {
                models.0.insert(id, fields);
            } else if let Some(name) = fields.name.strip_prefix("weapon_") {
                models.1.insert(name, fields);
            }
        }
    }
    Ok((models, paints))
}

fn model_fields<'a>(kv: &mut KeyValues<'a>) -> io::Result<ModelFields<'a>> {
    let mut fields = ModelFields::default();
    while let Some((key, value)) = kv.entry()? {
        match (key, value) {
            ("name", Token::Text(text)) => fields.name = text,
            ("prefab", Token::Text(text)) => fields.prefab = text,
            ("model_view" | "model_viewmodel" | "model_first_person", Token::Text(text)) => {
                fields.view = text
            }
            ("model_player", Token::Text(text)) => fields.player = text,
            ("model_world", Token::Text(text)) => fields.world = text,
            ("paint_data", Token::Open) => {
                while let Some((key, value)) = kv.entry()? {
                    if key != "PaintableMaterial0" || value != Token::Open {
                        kv.skip(value)?;
                        continue;
                    }
                    while let Some((key, value)) = kv.entry()? {
                        match (key, value) {
                            ("Name", Token::Text(text)) => fields.paint_name = text,
                            _ => kv.skip(value)?,
                        }
                    }
                }
            }
            _ => kv.skip(value)?,
        }
    }
    Ok(fields)
}

fn inherited<'a>(
    fields: &'a ModelFields<'a>,
    prefabs: &'a BTreeMap<&str, ModelFields<'a>>,
    field: fn(&ModelFields<'a>) -> &'a str,
    depth: u8,
) -> Option<&'a str> {
    let value = field(fields);
    if !value.is_empty() {
        return Some(value);
    }
    if depth == 16 {
        return None;
    }
    fields
        .prefab
        .split_ascii_whitespace()
        .find_map(|name| inherited(prefabs.get(name)?, prefabs, field, depth + 1))
}

fn has_weapon_model(name: &str, models: &SchemaModels<'_>) -> bool {
    let fields = &models.1[name];
    [
        inherited(fields, &models.0, |f| f.view, 0),
        inherited(fields, &models.0, |f| f.player, 0),
        inherited(fields, &models.0, |f| f.world, 0),
    ]
    .into_iter()
    .flatten()
    .any(|path| path.starts_with("weapons/models/") || path.starts_with("models/weapons/"))
}

fn resolve_models<'a>(
    models: &'a SchemaModels<'a>,
    listed: &BTreeSet<String>,
) -> BTreeMap<&'a str, Model<'a>> {
    let lookup = |path: &str| {
        let path = path.to_ascii_lowercase();
        let compiled = if path.ends_with(".vmdl") {
            format!("{path}_c")
        } else {
            path
        };
        listed.contains(&compiled).then_some(compiled)
    };
    let view_by_name: BTreeMap<_, _> = listed
        .iter()
        .filter(|path| path.ends_with(".vmdl_c"))
        .filter_map(|path| {
            let basename = path.rsplit('/').next()?.strip_suffix(".vmdl_c")?;
            let stem = basename.strip_prefix("v_weapon_").or_else(|| {
                path.contains("/v_models/")
                    .then(|| basename.strip_prefix("v_"))
                    .flatten()
            })?;
            Some((stem, path))
        })
        .collect();
    models
        .1
        .iter()
        .filter_map(|(&name, fields)| {
            let field = |selector| inherited(fields, &models.0, selector, 0);
            let paint_name = field(|f| f.paint_name).unwrap_or_default();
            let explicit_view = field(|f| f.view).and_then(lookup);
            let named_view = || {
                view_by_name
                    .get(name)
                    .or_else(|| view_by_name.get(paint_name))
                    .map(|path| (*path).clone())
            };
            let (source, first_person) = if let Some(path) = explicit_view.or_else(named_view) {
                (path, true)
            } else {
                (
                    field(|f| f.player)
                        .and_then(lookup)
                        .or_else(|| field(|f| f.world).and_then(lookup))?,
                    false,
                )
            };
            Some((
                name,
                Model {
                    source,
                    first_person,
                    paint_name,
                },
            ))
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    #[ignore = "requires a local CS2 installation and Source2Viewer"]
    fn exports_local_weapon_pbr_and_paint() {
        let install = crate::find_cs2().unwrap();
        let exporter = crate::find_source2viewer().unwrap();
        let root =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../target/weapon-probe/integration");
        let request = |paint_kit, wear, seed| WeaponRequest {
            name: "AK-47".into(),
            skin: Some(WeaponSkin {
                paint_kit,
                wear,
                seed,
            }),
        };
        let fixtures = [
            request(795, 0.10, 12),
            request(795, 0.10, 73),
            request(795, 0.53, 12),
            request(600, 0.18, 12),
        ];
        let report = export_weapons(&install, &exporter, &root, &fixtures, true).unwrap();
        assert!(report.skipped.is_empty(), "{report:#?}");
        assert_eq!(report.exported, 5);
        let dir = root.join("ak47");
        let default = validate_gltf(&dir.join("default/weapon.gltf")).unwrap();
        assert_eq!(default["meshes"].as_array().unwrap().len(), 1);
        assert_eq!(default["meshes"][0]["name"], "weapon_rif_ak47.body_hd");
        let mut colors = Vec::new();
        for fixture in &fixtures {
            let skin_dir = dir.join(fixture.skin.unwrap().key());
            let doc = validate_gltf(&skin_dir.join("weapon.gltf")).unwrap();
            assert_eq!(doc["meshes"][0]["name"], "weapon_rif_ak47.body_legacy");
            let mats = doc["materials"].as_array().unwrap();
            assert!(mats.iter().any(|m| m["name"] == "ak47"
                && m["normalTexture"]["index"].is_number()
                && m["pbrMetallicRoughness"]["metallicRoughnessTexture"]["index"].is_number()));
            colors.push(fs::read(skin_dir.join("c2u_skin_color.png")).unwrap());
        }
        assert_ne!(colors[0], colors[1]);
        assert_ne!(colors[0], colors[2]);
        let reused = export_weapons(&install, &exporter, &root, &fixtures, false).unwrap();
        assert_eq!(reused.reused, 5);
    }

    #[test]
    #[ignore = "requires a local CS2 installation and Source2Viewer"]
    fn exports_local_gunsmith_and_normal_override() {
        let install = crate::find_cs2().unwrap();
        let exporter = crate::find_source2viewer().unwrap();
        let root =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../target/weapon-probe/scene-samples");
        let request = |name: &str, paint_kit, wear, seed| WeaponRequest {
            name: name.into(),
            skin: Some(WeaponSkin {
                paint_kit,
                wear,
                seed,
            }),
        };
        let p250 = request("p250", 592, f32::from_bits(0x3f15fb7d), 421);
        let deagle = request("deagle", 945, 0.18, 12);
        let fixtures = [p250.clone(), deagle.clone()];
        let report = export_weapons(&install, &exporter, &root, &fixtures, true).unwrap();
        assert!(report.skipped.is_empty(), "{report:#?}");
        assert_eq!(report.exported, 4);
        assert!(
            root.join("p250")
                .join(p250.skin.unwrap().key())
                .join("c2u_skin_orm.png")
                .is_file()
        );
        assert!(
            root.join("deagle")
                .join(deagle.skin.unwrap().key())
                .join("c2u_skin_normal.png")
                .is_file()
        );
    }

    #[test]
    #[ignore = "requires a local CS2 installation and Source2Viewer"]
    fn exports_local_anodized_multicolored_demo_knives() {
        let install = crate::find_cs2().unwrap();
        let exporter = crate::find_source2viewer().unwrap();
        let root =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../target/weapon-probe/anodized-multi");
        // Exact paint kit, f32 wear bits and seed from the imported demo fixture.
        let fixtures = [
            ("knife_butterfly", 415, 0x3d941f70, 707),
            ("knife_butterfly", 568, 0x3ce451f3, 166),
            ("knife_butterfly", 618, 0x3c104e1c, 376),
            ("knife_karambit", 415, 0x3b41272d, 328),
            ("knife_karambit", 415, 0x3c39680a, 541),
            ("knife_karambit", 415, 0x3c6e3eb3, 26),
            ("knife_karambit", 420, 0x3d95b2b4, 572),
            ("knife_karambit", 568, 0x3c2696b0, 510),
            ("knife_karambit", 569, 0x3cc5bb1e, 924),
            ("knife_stiletto", 421, 0x3bd5768e, 247),
        ];
        let requests = fixtures.map(|(name, paint_kit, wear, seed)| WeaponRequest {
            name: name.into(),
            skin: Some(WeaponSkin {
                paint_kit,
                wear: f32::from_bits(wear),
                seed,
            }),
        });
        let report = export_weapons(&install, &exporter, &root, &requests, true).unwrap();
        assert!(report.skipped.is_empty(), "{report:#?}");
        assert_eq!(report.exported, fixtures.len() + 3);
        let manifest: Manifest =
            serde_json::from_slice(&fs::read(report.manifest).unwrap()).unwrap();
        for request in &requests {
            let skin = request.skin.unwrap();
            let variant = &manifest.weapons[&request.name].skins[&skin.key()];
            let record = variant.paint.as_ref().unwrap();
            assert_eq!(record.paint_kit, skin.paint_kit);
            assert_eq!(record.wear.to_bits(), skin.wear.to_bits());
            assert_eq!(record.seed, skin.seed);
            assert_eq!(record.status, "approximate");
            let doc = validate_gltf(&root.join(&variant.gltf)).unwrap();
            let primitive = &doc["meshes"][0]["primitives"][0];
            let material = primitive["material"].as_u64().unwrap() as usize;
            let pbr = &doc["materials"][material]["pbrMetallicRoughness"];
            for (field, uri) in [
                ("baseColorTexture", "c2u_skin_color.png"),
                ("metallicRoughnessTexture", "c2u_skin_orm.png"),
            ] {
                let texture = pbr[field]["index"].as_u64().unwrap() as usize;
                let image = doc["textures"][texture]["source"].as_u64().unwrap() as usize;
                assert_eq!(doc["images"][image]["uri"], uri);
            }
        }
        let cached = export_weapons(&install, &exporter, &root, &requests, false).unwrap();
        assert_eq!(cached.reused, fixtures.len() + 3);
        assert!(cached.skipped.is_empty(), "{cached:#?}");
    }

    #[test]
    #[ignore = "requires a local CS2 installation and Source2Viewer"]
    fn exports_local_triplanar_paints() {
        let install = crate::find_cs2().unwrap();
        let exporter = crate::find_source2viewer().unwrap();
        let root =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../target/weapon-probe/triplanar");
        let requests = [
            ("glock", 799, 0x3be06acb, 850),
            ("knife_m9_bayonet", 175, 0x3eb54083, 201),
            ("usp_silencer", 796, 0x3dcb5cb8, 459),
        ]
        .map(|(name, paint_kit, wear, seed)| WeaponRequest {
            name: name.into(),
            skin: Some(WeaponSkin {
                paint_kit,
                wear: f32::from_bits(wear),
                seed,
            }),
        });
        let report = export_weapons(&install, &exporter, &root, &requests, true).unwrap();
        assert!(report.skipped.is_empty(), "{report:#?}");
        assert_eq!(report.exported, 6);
        let manifest =
            serde_json::from_slice::<Manifest>(&fs::read(report.manifest).unwrap()).unwrap();
        for request in requests {
            let key = request.skin.unwrap().key();
            let variant = &manifest.weapons[&request.name].skins[&key];
            let path = root.join(&variant.gltf);
            let doc = validate_gltf(&path).unwrap();
            let images = doc["images"].as_array().unwrap();
            assert!(images.iter().any(|im| im["uri"] == "c2u_skin_color.png"));
            assert!(images.iter().any(|im| im["uri"] == "c2u_skin_orm.png"));
            let paint = variant.paint.as_ref().unwrap();
            assert_eq!(paint.status, "approximate");
            assert!(
                paint
                    .limitations
                    .iter()
                    .any(|f| f == "offline_triplanar_filter_and_transform")
            );
        }
    }
}
