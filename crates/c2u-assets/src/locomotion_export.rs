//! Export the original third-person locomotion and action clips from local CS2 assets.

use crate::Cs2Install;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{SystemTime, UNIX_EPOCH};

const VERSION: u32 = 3;
const SETS: [&str; 3] = ["rifle", "pistol", "knife"];
const GAITS: [&str; 3] = ["run", "walk", "crouch"];
const DIRECTIONS: [&str; 8] = ["n", "ne", "e", "se", "s", "sw", "w", "nw"];
const AIR_DIRECTIONS: [&str; 5] = ["stand", "n", "e", "s", "w"];
const TURNS: [&str; 6] = ["23", "34", "45", "loop_45", "loop_90", "loop_180"];

// Canonical weapon cache key, worldmodel directory, and primary deploy clip suffix.
const DRAW_CLIPS: &[(&str, &str, &str)] = &[
    ("c4", "equipment/c4", "c4"),
    ("healthshot", "equipment/healthshot", "healthshot"),
    ("grenade", "grenade/_default_grenade", "grenade"),
    ("molotov", "grenade/grenade_molotov", "molotov"),
    ("knife", "knife/default_ct", "default_ct"),
    ("knife_t", "knife/default_t", "default_t"),
    ("bayonet", "knife/knife_bayonet", "bayonet"),
    ("knife_butterfly", "knife/knife_butterfly", "butterfly"),
    ("knife_canis", "knife/knife_canis", "canis"),
    ("knife_cord", "knife/knife_cord", "cord"),
    ("knife_css", "knife/knife_css", "css"),
    ("knife_falchion", "knife/knife_falchion", "falchion"),
    ("knife_flip", "knife/knife_flip", "flip"),
    ("knife_gut", "knife/knife_gut", "gut"),
    ("knife_gypsy_jackknife", "knife/knife_navaja", "navaja"),
    ("knife_karambit", "knife/knife_karambit", "karambit"),
    ("knife_kukri", "knife/knife_kukri", "kukri"),
    ("knife_m9_bayonet", "knife/knife_m9", "m9"),
    ("knife_outdoor", "knife/knife_outdoor", "outdoor"),
    ("knife_push", "knife/knife_push", "push"),
    ("knife_skeleton", "knife/knife_skeleton", "skeleton"),
    ("knife_stiletto", "knife/knife_stiletto", "stiletto"),
    ("knife_survival_bowie", "knife/knife_bowie", "bowie"),
    ("knife_tactical", "knife/knife_tactical", "tactical"),
    ("knife_ursus", "knife/knife_ursus", "ursus"),
    ("knife_widowmaker", "knife/knife_talon", "talon"),
    ("cz75a", "pistol/pistol_cz75a", "cz75a"),
    ("deagle", "pistol/pistol_deagle", "deagle"),
    ("elite", "pistol/pistol_elite", "elite"),
    ("fiveseven", "pistol/pistol_fiveseven", "fiveseven"),
    ("glock", "pistol/pistol_glock", "glock"),
    ("hkp2000", "pistol/pistol_hkp2000", "hkp"),
    ("p250", "pistol/pistol_p250", "p250"),
    ("revolver", "pistol/pistol_revolver", "revolver"),
    ("taser", "pistol/pistol_taser", "taser"),
    ("tec9", "pistol/pistol_tec9", "tec9"),
    ("usp_silencer", "pistol/pistol_usp", "usp"),
    ("ak47", "rifle/rifle_ak", "ak"),
    ("aug", "rifle/rifle_aug", "aug"),
    ("awp", "rifle/rifle_awp", "awp"),
    ("bizon", "rifle/rifle_bizon", "bizon"),
    ("famas", "rifle/rifle_famas", "famas"),
    ("g3sg1", "rifle/rifle_g3sg1", "g3sg1"),
    ("galilar", "rifle/rifle_galilar", "galilar"),
    ("m249", "rifle/rifle_m249", "m249"),
    ("m4a1", "rifle/rifle_m4a4", "m4a4"),
    ("m4a1_silencer", "rifle/rifle_m4a1_silencer", "m4a1s"),
    ("mac10", "rifle/rifle_mac10", "mac10"),
    ("mag7", "rifle/rifle_mag7", "mag7"),
    ("mp5sd", "rifle/rifle_mp5sd", "mp5sd"),
    ("mp7", "rifle/rifle_mp7", "mp7"),
    ("mp9", "rifle/rifle_mp9", "mp9"),
    ("negev", "rifle/rifle_negev", "negev"),
    ("nova", "rifle/rifle_nova", "nova"),
    ("p90", "rifle/rifle_p90", "p90"),
    ("sawedoff", "rifle/rifle_sawedoff", "sawedoff"),
    ("scar20", "rifle/rifle_scar", "scar20"),
    ("sg556", "rifle/rifle_sg556", "sg556"),
    ("ssg08", "rifle/rifle_ssg08", "ssg08"),
    ("ump45", "rifle/rifle_ump45", "ump45"),
    ("xm1014", "rifle/rifle_xm1014", "xm1014"),
];

#[derive(Debug, PartialEq, Serialize, Deserialize)]
pub struct WorldDrawClips {
    standing: String,
    crouched: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    throw: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    throw_crouch: Option<String>,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct LocomotionManifest {
    pub version: u32,
    pub sets: BTreeMap<String, BTreeMap<String, String>>,
    #[serde(default)]
    pub draws: BTreeMap<String, WorldDrawClips>,
    stamp: String,
    generation: String,
}

pub fn default_locomotion_cache_root() -> PathBuf {
    crate::default_cache_root().with_file_name("locomotion")
}

/// Export ground, air, turn, weapon draw, and grenade throw clips from the local worldmodel graphs.
/// Manifest paths are relative to the supplied cache directory and use slashes.
pub fn export_locomotion(
    cs2: &Cs2Install,
    viewer: &Path,
    cache: &Path,
    force: bool,
) -> io::Result<LocomotionManifest> {
    fs::create_dir_all(cache)?;
    if !fs::symlink_metadata(cache)?.is_dir() || is_link(&fs::symlink_metadata(cache)?) {
        return Err(invalid_data(
            "expected a regular locomotion cache directory",
        ));
    }
    let lock = OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(false)
        .open(cache.join("locomotion-export.lock"))?;
    lock.lock()?;

    let vpk = cs2.csgo_dir().join("pak01_dir.vpk");
    let core = cs2.root.join("game/core/pak01_dir.vpk");
    let stamp = format!(
        "{}\n{}\n{}\n{}",
        cs2.build_id().unwrap_or_default(),
        file_stamp(&vpk)?,
        if core.is_file() {
            file_stamp(&core)?
        } else {
            String::new()
        },
        file_stamp(viewer)?,
    );
    let manifest_path = cache.join("manifest.json");
    if !force {
        if let Ok(manifest) = read_json::<LocomotionManifest>(&manifest_path) {
            if manifest.version == VERSION
                && manifest.stamp == stamp
                && manifest.validate(cache).is_ok()
            {
                return Ok(manifest);
            }
        }
    }

    // Keep published files addressable by readers that already opened an older manifest.
    let generation = format!(
        "clips-{}-{}",
        std::process::id(),
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(io::Error::other)?
            .as_nanos(),
    );
    let stage = cache.join(&generation);
    fs::create_dir(&stage)?;
    let pending_manifest = stage.join("manifest.tmp");
    let result = (|| {
        let manifest = LocomotionManifest {
            version: VERSION,
            sets: clip_paths(&generation),
            draws: draw_paths(&generation),
            stamp,
            generation,
        };
        let filters = manifest
            .paths()
            .map(|(path, _)| {
                let (_, path) = path
                    .split_once('/')
                    .expect("generated path has a directory");
                format!("{}.vnmclip_c", path.trim_end_matches(".gltf"))
            })
            .collect::<BTreeSet<_>>()
            .into_iter()
            .collect::<Vec<_>>()
            .join(",");
        let output = Command::new(viewer)
            .arg("-i")
            .arg(&vpk)
            .arg("--game")
            .arg(cs2.csgo_dir())
            .arg("-f")
            .arg(filters)
            .arg("-o")
            .arg(&stage)
            .args([
                "--gltf_export_format",
                "gltf",
                "--gltf_export_animations",
                "-q",
            ])
            .output()?;
        if !output.status.success() {
            return Err(io::Error::other(format!(
                "Source2Viewer locomotion export failed ({}): {}\n{}",
                output.status,
                String::from_utf8_lossy(&output.stdout).trim(),
                String::from_utf8_lossy(&output.stderr).trim(),
            )));
        }
        // The CLI can exit successfully without producing all requested files.
        manifest.validate(cache)?;
        let pending = File::create(&pending_manifest)?;
        serde_json::to_writer_pretty(&pending, &manifest).map_err(io::Error::other)?;
        pending.sync_all()?;
        drop(pending);
        fs::rename(&pending_manifest, &manifest_path)?;
        Ok(manifest)
    })();
    if result.is_err() {
        let _ = fs::remove_dir_all(&stage);
    }
    result
}

impl LocomotionManifest {
    fn paths(&self) -> impl Iterator<Item = (&String, bool)> {
        let locomotion = self
            .sets
            .values()
            .flat_map(|set| set.values())
            .map(|path| (path, false));
        let draws = self
            .draws
            .values()
            .flat_map(|draw| {
                [&draw.standing, &draw.crouched]
                    .into_iter()
                    .chain(draw.throw.iter())
                    .chain(draw.throw_crouch.iter())
                    .map(|path| (path, true))
            });
        locomotion.chain(draws)
    }

    fn validate(&self, cache: &Path) -> io::Result<()> {
        if !self
            .generation
            .strip_prefix("clips-")
            .and_then(|suffix| suffix.split_once('-'))
            .is_some_and(|(pid, time)| pid.parse::<u32>().is_ok() && time.parse::<u128>().is_ok())
            || self.sets != clip_paths(&self.generation)
            || self.draws != draw_paths(&self.generation)
        {
            return Err(invalid_data("invalid locomotion manifest paths"));
        }
        for (path, is_draw) in self.paths().collect::<BTreeSet<_>>() {
            let file = cache.join(path);
            for dir in file
                .parent()
                .into_iter()
                .flat_map(Path::ancestors)
                .take_while(|dir| *dir != cache)
            {
                let meta = fs::symlink_metadata(dir)?;
                if !meta.is_dir() || is_link(&meta) {
                    return Err(invalid_data(format!(
                        "invalid cache directory {}",
                        dir.display()
                    )));
                }
            }
            validate_clip(&file, is_draw).map_err(|err| invalid_data(format!("{path}: {err}")))?;
        }
        Ok(())
    }
}

fn clip_paths(generation: &str) -> BTreeMap<String, BTreeMap<String, String>> {
    let keys: Vec<_> = ["idle".to_owned(), "idle_crouch".to_owned()]
        .into_iter()
        .chain(GAITS.into_iter().flat_map(|gait| {
            DIRECTIONS
                .into_iter()
                .map(move |dir| format!("{gait}_{dir}"))
        }))
        .collect();
    SETS.into_iter()
        .map(|set| {
            let folder = format!("{generation}/animation/anims/world/{set}/_default_{set}");
            let folder = folder.as_str();
            let paths = keys.iter().map(|key| {
                let path = format!("{folder}/{key}_{set}.gltf");
                (key.clone(), path)
            })
                .chain(["jump", "inair"].into_iter().flat_map(|action| {
                    ["", "_crouch"].into_iter().flat_map(move |stance| {
                        AIR_DIRECTIONS.into_iter().map(move |direction| {
                            let key = format!("{action}{stance}_{direction}");
                            let path = format!("{folder}/{key}_{set}.gltf");
                            (key, path)
                        })
                    })
                }))
                .chain(["left", "right"].into_iter().flat_map(|direction| {
                    TURNS.into_iter().flat_map(move |angle| {
                        ["", "_crouch"].into_iter().map(move |stance| {
                            let key = format!("turn_{direction}_{angle}{stance}");
                            // The worldmodel graph uses the standing asset for this input.
                            let clip = if set == "pistol" && key == "turn_right_23_crouch" {
                                "turn_right_23"
                            } else {
                                &key
                            };
                            let path = format!("{folder}/{clip}_{set}.gltf");
                            (key, path)
                        })
                    })
                }))
                .chain([("land", "land"), ("land_crouch", "crouch_land")].map(|(key, clip)| {
                    let suffix = if set == "knife" { String::new() } else { format!("_{set}") };
                    let path = format!("{generation}/animation/anims/world/shared/jump_additive_{clip}{suffix}.gltf");
                    (key.to_owned(), path)
                }))
                .collect();
            (set.to_owned(), paths)
        })
        .collect()
}

fn draw_paths(generation: &str) -> BTreeMap<String, WorldDrawClips> {
    // The worldmodel grenade graph shares the standing/crouched far throws with Molotov.
    let throws = format!("{generation}/animation/anims/world/grenade/_default_grenade");
    DRAW_CLIPS
        .iter()
        .map(|&(weapon, dir, suffix)| {
            let folder = format!("{generation}/animation/anims/world/{dir}");
            // The default T selector explicitly uses the CT crouched deploy.
            let crouched = match weapon {
                "mp9" => format!("{folder}/draw__crouch_mp9.gltf"),
                "usp_silencer" => format!("{folder}/draw_crouch_pistol.gltf"),
                "knife_t" => format!("{generation}/animation/anims/world/knife/default_ct/draw_crouch_default_ct.gltf"),
                _ => format!("{folder}/draw_crouch_{suffix}.gltf"),
            };
            let has_throw = matches!(weapon, "grenade" | "molotov");
            (weapon.to_owned(), WorldDrawClips {
                standing: format!("{folder}/draw_{suffix}.gltf"),
                crouched,
                throw: if weapon == "c4" { Some(format!("{folder}/planting.gltf")) } else {
                    has_throw.then(|| format!("{throws}/throw_overhand_grenade.gltf"))
                },
                throw_crouch: if weapon == "c4" { Some(format!("{folder}/planting_crouch.gltf")) } else {
                    has_throw.then(|| format!("{throws}/crouch_throw_far_grenade.gltf"))
                },
            })
        })
        .collect()
}

fn file_stamp(path: &Path) -> io::Result<String> {
    let meta = fs::metadata(path)?;
    let modified = meta
        .modified()?
        .duration_since(UNIX_EPOCH)
        .map_err(io::Error::other)?;
    Ok(format!(
        "{}:{}:{}",
        path.canonicalize()?.display(),
        meta.len(),
        modified.as_nanos()
    ))
}

fn validate_clip(path: &Path, is_draw: bool) -> io::Result<()> {
    let doc: Value = read_json(path)?;
    let nodes = doc["nodes"]
        .as_array()
        .ok_or_else(|| invalid_data("missing nodes"))?;
    let [animation] = doc["animations"]
        .as_array()
        .map(Vec::as_slice)
        .unwrap_or_default()
    else {
        return Err(invalid_data("expected one animation"));
    };
    let channels = animation["channels"]
        .as_array()
        .ok_or_else(|| invalid_data("missing animation channels"))?;
    let animates_bone = |name: &str| {
        channels.iter().any(|channel| {
            channel["target"]["node"]
                .as_u64()
                .and_then(|node| usize::try_from(node).ok())
                .and_then(|node| nodes.get(node))
                .is_some_and(|node| node["name"] == name)
        })
    };
    if doc["asset"]["version"] != "2.0"
        || !["root_motion", "pelvis", "wpn"]
            .into_iter()
            .all(animates_bone)
        || (is_draw
            && !["spine_0", "spine_3", "hand_L", "hand_R"]
                .into_iter()
                .all(animates_bone))
    {
        return Err(invalid_data("expected animated CS2 worldmodel bones"));
    }
    let [buffer] = doc["buffers"]
        .as_array()
        .map(Vec::as_slice)
        .unwrap_or_default()
    else {
        return Err(invalid_data("expected one glTF buffer"));
    };
    let sidecar = path.with_extension("bin");
    if buffer["uri"].as_str() != sidecar.file_name().and_then(|name| name.to_str())
        || buffer["byteLength"].as_u64() != Some(regular_file_size(&sidecar)?)
    {
        return Err(invalid_data("invalid glTF buffer"));
    }
    Ok(())
}

fn read_json<T: serde::de::DeserializeOwned>(path: &Path) -> io::Result<T> {
    regular_file_size(path)?;
    serde_json::from_reader(BufReader::new(File::open(path)?)).map_err(io::Error::other)
}

fn regular_file_size(path: &Path) -> io::Result<u64> {
    let meta = fs::symlink_metadata(path)?;
    if !meta.is_file() || is_link(&meta) || meta.len() == 0 {
        return Err(invalid_data(format!(
            "expected a non-empty regular file at {}",
            path.display()
        )));
    }
    Ok(meta.len())
}

fn is_link(meta: &fs::Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        meta.file_attributes() & 0x400 != 0
    }
    #[cfg(not(windows))]
    meta.file_type().is_symlink()
}

fn invalid_data(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}
