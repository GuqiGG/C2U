//! Export a player agent from the user's local CS2 installation.

use crate::{AssetError, Cs2Install, agent_items::parse_agent_items};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::collections::BTreeMap;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::UNIX_EPOCH;

const EXPORT_SETTINGS_VERSION: u32 = 2;
const STAMP_FILE: &str = "c2u-export.stamp";
const ITEMS_FILE: &str = "scripts/items/items_game.txt";

#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord)]
pub struct AgentModel {
    family: String,
    stem: String,
}

impl AgentModel {
    pub fn parse(path: &str) -> Result<Self, AssetError> {
        let normalized = path.replace('\\', "/").to_ascii_lowercase();
        let pieces: Vec<_> = normalized.split('/').collect();
        let ["agents" | "characters", "models", family, file] = pieces.as_slice() else {
            return Err(AssetError::BadAgentPath(path.into()));
        };
        let stem = file
            .strip_suffix(".vmdl_c")
            .or_else(|| file.strip_suffix(".vmdl"));
        let valid_name = |s: &str| {
            s.len() <= 96
                && s.bytes()
                    .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'_')
        };
        let Some(stem) = stem.filter(|stem| {
            (stem == family
                || stem
                    .strip_prefix(family)
                    .is_some_and(|suffix| suffix.starts_with('_')))
                && valid_name(stem)
        }) else {
            return Err(AssetError::BadAgentPath(path.into()));
        };
        if !valid_name(family)
            || !["ctm_", "tm_"].iter().any(|prefix| {
                family
                    .strip_prefix(prefix)
                    .is_some_and(|suffix| !suffix.is_empty())
            })
        {
            return Err(AssetError::BadAgentPath(path.into()));
        }
        Ok(Self {
            family: (*family).into(),
            stem: stem.into(),
        })
    }

    pub(crate) fn resource_path(&self) -> String {
        // characters/models contains placeholder copies for these same agents.
        format!("agents/models/{}/{}.vmdl_c", self.family, self.stem)
    }

    pub fn relative_gltf(&self) -> String {
        format!("{}/{}/{}.gltf", self.family, self.stem, self.stem)
    }
}

#[derive(Debug, Default, Serialize, Deserialize)]
pub struct AgentManifest {
    pub by_id: BTreeMap<u32, String>,
    pub by_path: BTreeMap<String, String>,
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub map_defaults: BTreeMap<String, BTreeMap<u32, String>>,
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub by_glove: BTreeMap<String, String>,
}

impl AgentManifest {
    pub fn write_to(&self, path: &Path) -> io::Result<()> {
        let mut tmp_name = path.as_os_str().to_os_string();
        tmp_name.push(format!(".{}.tmp", std::process::id()));
        let tmp = PathBuf::from(tmp_name);
        let mut file = OpenOptions::new().write(true).create_new(true).open(&tmp)?;
        let result = (|| {
            serde_json::to_writer_pretty(&mut file, self).map_err(io::Error::other)?;
            file.flush()
        })();
        drop(file);
        let result = result.and_then(|()| fs::rename(&tmp, path));
        if result.is_err() {
            let _ = fs::remove_file(&tmp);
        }
        result
    }
}

pub fn default_agent_cache_root() -> PathBuf {
    crate::default_cache_root().with_file_name("agents")
}

pub struct AgentExporter<'a> {
    root: PathBuf,
    vpk: PathBuf,
    exporter: &'a Path,
    stamp: String,
    _lock: File,
}

impl<'a> AgentExporter<'a> {
    pub fn new(cs2: &Cs2Install, exporter: &'a Path, root: &Path) -> Result<Self, AssetError> {
        let vpk = cs2.csgo_dir().join("pak01_dir.vpk");
        let core = cs2.root.join("game/core/pak01_dir.vpk");
        fs::create_dir_all(root)?;
        // Serialize cache publication and index updates across processes.
        let lock = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(false)
            .open(root.join("agent-export.lock"))?;
        lock.lock()?;
        let stamp = format!(
            "settings={EXPORT_SETTINGS_VERSION}\nbuild={}\nvpk={}\ncore={}\nexporter={}\n",
            cs2.build_id().unwrap_or_default(),
            file_id(&vpk)?,
            if core.is_file() {
                file_id(&core)?
            } else {
                String::new()
            },
            file_id(exporter)?
        );
        Ok(Self {
            root: root.to_path_buf(),
            vpk,
            exporter,
            stamp,
            _lock: lock,
        })
    }

    pub fn items(&self) -> Result<BTreeMap<u32, AgentModel>, AssetError> {
        let models = parse_agent_items(&self.items_text()?)?;
        if models.is_empty() {
            return Err(invalid_asset("no agents in CS2 items_game.txt").into());
        }
        Ok(models)
    }

    pub fn map_default_models(
        &self,
        map: &str,
    ) -> Result<BTreeMap<u32, Vec<AgentModel>>, AssetError> {
        let file = "gamemodes.txt";
        let text = self.cached_text(file, "gamemodes-cache", "\"GameModes.txt\"")?;
        Ok(crate::agent_items::parse_map_models(&text, map)?)
    }

    pub(crate) fn items_text(&self) -> Result<String, AssetError> {
        self.cached_text(ITEMS_FILE, "items-cache", "\"items_game\"")
    }

    fn cached_text(
        &self,
        resource: &str,
        folder: &str,
        root_key: &str,
    ) -> Result<String, AssetError> {
        let dir = self.root.join(folder);
        check_cache_dir(&dir)?;
        let items = dir.join(resource);
        let source_subdirectories_are_safe = || -> io::Result<()> {
            for parent in items
                .parent()
                .into_iter()
                .flat_map(Path::ancestors)
                .take_while(|p| *p != dir)
            {
                check_cache_dir(parent)?;
            }
            Ok(())
        };
        if current_stamp(&dir, &self.stamp) {
            source_subdirectories_are_safe()?;
            if let Ok(text) = read_cached_text(&items, root_key) {
                return Ok(text);
            }
        }
        let stage = self.start_staging(&dir)?;
        let result = (|| {
            self.run(resource, &stage, &[])?;
            let text = read_cached_text(&stage.join(resource), root_key)?;
            self.finish_staging(&stage, &dir)?;
            Ok(text)
        })();
        if result.is_err() {
            let _ = fs::remove_dir_all(&stage);
        }
        result
    }

    pub fn export(&self, model: &AgentModel, force: bool) -> Result<(PathBuf, bool), AssetError> {
        let family = self.root.join(&model.family);
        check_cache_dir(&family)?;
        fs::create_dir_all(&family)?;
        let dir = family.join(&model.stem);
        check_cache_dir(&dir)?;
        let filename = format!("{}.gltf", model.stem);
        let gltf = dir.join(&filename);
        if !force && current_stamp(&dir, &self.stamp) && validate_gltf(&gltf).is_ok() {
            return Ok((gltf, false));
        }
        let stage = self.start_staging(&dir)?;
        let result = (|| {
            let resource = model.resource_path();
            let output = stage.join(&filename);
            self.run(
                &resource,
                &output,
                &["--gltf_export_format", "gltf", "--gltf_textures_adapt"],
            )?;
            validate_gltf(&output).map_err(|err| AssetError::AgentExportFailed {
                resource,
                details: err.to_string(),
            })?;
            self.finish_staging(&stage, &dir)?;
            Ok((gltf, true))
        })();
        if result.is_err() {
            let _ = fs::remove_dir_all(&stage);
        }
        result
    }

    pub fn merge_index(&self, additions: AgentManifest) -> io::Result<()> {
        let stamp = self.root.join("index.stamp");
        let path = self.root.join("index.json");
        let mut index: AgentManifest = if fs::read_to_string(&stamp).is_ok_and(|s| s == self.stamp)
        {
            fs::read(&path)
                .ok()
                .and_then(|bytes| serde_json::from_slice(&bytes).ok())
                .unwrap_or_default()
        } else {
            AgentManifest::default()
        };
        index.by_id.extend(additions.by_id);
        index.by_path.extend(additions.by_path);
        for (map, defaults) in additions.map_defaults {
            index.map_defaults.entry(map).or_default().extend(defaults);
        }
        index.write_to(&path)?;
        fs::write(stamp, &self.stamp)
    }

    fn start_staging(&self, dir: &Path) -> io::Result<PathBuf> {
        let stage = dir.with_extension("partial");
        if check_cache_dir(&stage)? {
            fs::remove_dir_all(&stage)?;
        }
        fs::create_dir(&stage)?;
        Ok(stage)
    }

    fn finish_staging(&self, stage: &Path, dir: &Path) -> io::Result<()> {
        fs::write(stage.join(STAMP_FILE), &self.stamp)?;
        let backup = dir.with_extension("previous");
        let had_backup = check_cache_dir(&backup)?;
        let had_dir = check_cache_dir(dir)?;
        if had_backup && !had_dir {
            fs::rename(&backup, dir)?;
        } else if had_backup {
            fs::remove_dir_all(&backup)?;
        }
        if had_dir || had_backup {
            fs::rename(dir, &backup)?;
        }
        if let Err(err) = fs::rename(stage, dir) {
            if had_dir || had_backup {
                fs::rename(backup, dir)?;
            }
            return Err(err);
        }
        if had_dir || had_backup {
            let _ = fs::remove_dir_all(backup);
        }
        Ok(())
    }

    fn run(&self, resource: &str, output: &Path, options: &[&str]) -> Result<(), AssetError> {
        let result = Command::new(self.exporter)
            .arg("-i")
            .arg(&self.vpk)
            .args(["-f", resource, "-o"])
            .arg(output)
            .args(options)
            .output()?;
        if !result.status.success() {
            let log = format!(
                "{}\n{}",
                String::from_utf8_lossy(&result.stdout),
                String::from_utf8_lossy(&result.stderr)
            );
            let lines: Vec<_> = log.lines().rev().take(10).collect();
            return Err(AssetError::AgentExportFailed {
                resource: resource.into(),
                details: format!(
                    "{}\n{}",
                    result.status,
                    lines.into_iter().rev().collect::<Vec<_>>().join("\n")
                ),
            });
        }
        Ok(())
    }
}

fn current_stamp(dir: &Path, stamp: &str) -> bool {
    fs::read_to_string(dir.join(STAMP_FILE)).is_ok_and(|value| value == stamp)
}

fn file_id(path: &Path) -> io::Result<String> {
    let metadata = fs::metadata(path)?;
    let modified = metadata
        .modified()?
        .duration_since(UNIX_EPOCH)
        .map_err(io::Error::other)?;
    Ok(format!(
        "{}:{}:{}",
        path.canonicalize()?.display(),
        metadata.len(),
        modified.as_nanos()
    ))
}

fn read_cached_text(path: &Path, root_key: &str) -> io::Result<String> {
    let mut text = String::new();
    regular_file(path)?.read_to_string(&mut text)?;
    if !text.contains(root_key) {
        return Err(invalid_asset(format!(
            "missing {root_key} in {}",
            path.display()
        )));
    }
    Ok(text)
}

fn invalid_asset(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

fn is_link(meta: &fs::Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        // Includes directory junctions and file symlinks.
        return meta.file_attributes() & 0x400 != 0;
    }
    #[cfg(not(windows))]
    meta.file_type().is_symlink()
}

fn check_cache_dir(path: &Path) -> io::Result<bool> {
    match fs::symlink_metadata(path) {
        Ok(meta) if meta.is_dir() && !is_link(&meta) => Ok(true),
        Ok(_) => Err(invalid_asset(format!(
            "unsafe cache directory {}",
            path.display()
        ))),
        Err(err) if err.kind() == io::ErrorKind::NotFound => Ok(false),
        Err(err) => Err(err),
    }
}

fn regular_file(path: &Path) -> io::Result<File> {
    let meta = fs::symlink_metadata(path)?;
    if !meta.is_file() || is_link(&meta) || meta.len() == 0 {
        return Err(invalid_asset(format!(
            "expected a non-empty regular file at {}",
            path.display()
        )));
    }
    File::open(path)
}

fn validate_gltf(path: &Path) -> io::Result<()> {
    let gltf: Value = serde_json::from_reader(io::BufReader::new(regular_file(path)?))
        .map_err(io::Error::other)?;
    let invalid_gltf = || {
        invalid_asset(format!(
            "{} lacks a skinned, textured third-person mesh",
            path.display()
        ))
    };
    let nonempty = |key| {
        gltf[key]
            .as_array()
            .filter(|array| !array.is_empty())
            .ok_or_else(invalid_gltf)
    };
    let nodes = nonempty("nodes")?;
    let meshes = nonempty("meshes")?;
    let skins = nonempty("skins")?;
    let materials = nonempty("materials")?;
    let textures = nonempty("textures")?;
    let images = nonempty("images")?;
    let buffers = nonempty("buffers")?;
    let index = |value: &Value| {
        value
            .as_u64()
            .and_then(|number| usize::try_from(number).ok())
    };
    let has_skinned_body = nodes.iter().any(|node| {
        let Some(skin) = index(&node["skin"]).and_then(|i| skins.get(i)) else { return false };
        let Some(joints) = skin["joints"].as_array() else { return false };
        if joints.is_empty() || !joints.iter().all(|joint| index(joint).is_some_and(|i| i < nodes.len())) {
            return false;
        }
        index(&node["mesh"]).and_then(|i| meshes.get(i)).is_some_and(|mesh| {
            mesh["name"].as_str().is_some_and(|name| name.ends_with(".thirdperson_body"))
                && mesh["primitives"].as_array().is_some_and(|primitives| {
                    primitives.iter().any(|p| {
                        let albedo = index(&p["material"]).and_then(|i| materials.get(i))
                            .and_then(|material| index(&material["pbrMetallicRoughness"]["baseColorTexture"]["index"]))
                            .and_then(|i| textures.get(i)).and_then(|texture| index(&texture["source"]));
                        index(&p["attributes"]["JOINTS_0"]).is_some() && index(&p["attributes"]["WEIGHTS_0"]).is_some()
                            && albedo.is_some_and(|i| i < images.len())
                    })
                })
        })
    });
    if gltf["asset"]["version"] != "2.0" || !has_skinned_body {
        return Err(invalid_gltf());
    }
    let sidecar = |value: &Value, suffix: &str| {
        let uri = value
            .as_str()
            .filter(|s| {
                s.ends_with(suffix)
                    && !s.starts_with('.')
                    && s.bytes()
                        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'-' | b'.'))
            })
            .ok_or_else(|| invalid_asset(format!("unsafe glTF sidecar URI {value}")))?;
        regular_file(&path.with_file_name(uri))
    };
    for buffer in buffers {
        let file = sidecar(&buffer["uri"], ".bin")?;
        let size = file.metadata()?.len();
        if buffer["byteLength"].as_u64() != Some(size) {
            return Err(invalid_asset(format!(
                "incorrect buffer length for {}",
                buffer["uri"]
            )));
        }
    }
    for image in images {
        let mut file = sidecar(&image["uri"], ".png")?;
        let mut signature = [0; 8];
        file.read_exact(&mut signature)?;
        if signature != *b"\x89PNG\r\n\x1a\n" {
            return Err(invalid_asset(format!(
                "invalid PNG signature for {}",
                image["uri"]
            )));
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn canonicalizes_compiled_and_legacy_paths_and_rejects_other_resources() {
        let model = AgentModel::parse(r"AGENTS\Models\CTM_SAS\CTM_SAS_VariantF.vmdl_c").unwrap();
        assert_eq!(
            model,
            AgentModel::parse("characters/models/ctm_sas/ctm_sas_variantf.vmdl").unwrap()
        );
        assert_eq!(
            model.relative_gltf(),
            "ctm_sas/ctm_sas_variantf/ctm_sas_variantf.gltf"
        );
        for invalid in [
            "../agents/models/ctm_sas/ctm_sas.vmdl",
            "agents/models/ctm_sas/../ctm_sas.vmdl",
            "agents/models/ctm_sas/ctm_sas.vmdl_c*",
            "agents/models/ctm_sas/ctm_sas.vmdl_c,trick",
            "agents/models/ctm_sas/ctm_sas.vmdl:stream",
            "agents/models/ctm_sas/tm_leet.vmdl",
            "agents/models/shared/gloves.vmdl",
            "C:/agents/models/ctm_sas/ctm_sas.vmdl",
        ] {
            assert!(AgentModel::parse(invalid).is_err(), "{invalid}");
        }
    }
}
