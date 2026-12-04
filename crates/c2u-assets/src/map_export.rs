//! Map export: CS2 `.vmap_c` → glTF via the Source2Viewer (ValveResourceFormat) CLI.
//!
//! The export contains world geometry, every model placed by the map's
//! entities, and their materials/textures. Baked lighting is not exported (the
//! renderer lights the map itself). Results are cached per map and per CS2
//! build, so each map is exported once per game update.

use crate::{AssetError, Cs2Install};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::UNIX_EPOCH;

/// Bump when export or post-processing changes, to invalidate old caches.
const EXPORT_SETTINGS_VERSION: u32 = 7;
/// Multiplier for the generated normal slopes. Zero preserves the source materials.
pub const DEFAULT_NORMAL_STRENGTH: f32 = 1.0;
const STAMP_FILE: &str = "c2u-export.stamp";
const EXE_NAME: &str = "Source2Viewer-CLI.exe";

/// A map exported to glTF.
#[derive(Debug, Clone)]
pub struct MapExport {
    /// The map's glTF file (`<dir>/<map>.gltf`), textures and buffers beside it.
    pub gltf: PathBuf,
    /// Collision geometry (`<dir>/<map>_physics.gltf`), if the exporter wrote it.
    pub physics_gltf: Option<PathBuf>,
    pub dir: PathBuf,
    /// False when an up-to-date cached export was reused.
    pub fresh: bool,
}

/// `%LOCALAPPDATA%\C2U\maps`.
pub fn default_cache_root() -> PathBuf {
    std::env::var_os("LOCALAPPDATA")
        .map(PathBuf::from)
        .unwrap_or_else(std::env::temp_dir)
        .join("C2U")
        .join("maps")
}

/// Finds the exporter: `C2U_SOURCE2VIEWER`, then `tools/source2viewer/` next to
/// this executable or in any parent directory (covers both the installed app and
/// `target/release` in a source checkout).
pub fn find_source2viewer() -> Option<PathBuf> {
    if let Some(p) = std::env::var_os("C2U_SOURCE2VIEWER").map(PathBuf::from) {
        return p.is_file().then_some(p);
    }
    let exe = std::env::current_exe().ok()?;
    exe.ancestors()
        .skip(1)
        .map(|dir| dir.join("tools").join("source2viewer").join(EXE_NAME))
        .find(|p| p.is_file())
}

/// Exports `map_name` from `cs2` into `cache_root/<map_name>/`, reusing a cached
/// export when the game build and exporter are unchanged (unless `force`).
pub fn export_map(
    cs2: &Cs2Install,
    exporter: &Path,
    map_name: &str,
    cache_root: &Path,
    force: bool,
) -> Result<MapExport, AssetError> {
    export_map_with_normal_strength(cs2, exporter, map_name, cache_root, force, DEFAULT_NORMAL_STRENGTH)
}

/// Exports or reuses a map with the requested strength for generated normals.
pub fn export_map_with_normal_strength(
    cs2: &Cs2Install,
    exporter: &Path,
    map_name: &str,
    cache_root: &Path,
    force: bool,
    normal_strength: f32,
) -> Result<MapExport, AssetError> {
    if !normal_strength.is_finite() || normal_strength < 0.0 {
        return Err(AssetError::BadNormalStrength(normal_strength));
    }
    if map_name.is_empty() || !map_name.chars().all(|c| c.is_ascii_alphanumeric() || c == '_') {
        return Err(AssetError::BadMapName(map_name.to_string()));
    }
    let vpk = cs2
        .map_vpk(map_name)
        .ok_or_else(|| AssetError::MapNotFound(map_name.to_string(), cs2.maps_dir()))?;

    let dir = cache_root.join(map_name);
    let stamp = cache_stamp(cs2, &vpk, exporter, normal_strength.max(0.0))?;
    // Serialize exports to the same map cache, including staging and validation.
    std::fs::create_dir_all(cache_root)?;
    let lock = std::fs::OpenOptions::new().write(true).create(true).truncate(false)
        .open(cache_root.join(format!(".{map_name}.lock")))?;
    lock.lock()?;
    let result = |fresh| {
        let physics = dir.join(format!("{map_name}_physics.gltf"));
        MapExport {
            gltf: dir.join(format!("{map_name}.gltf")),
            physics_gltf: physics.is_file().then_some(physics),
            dir: dir.clone(),
            fresh,
        }
    };

    if !force
        && dir.join(format!("{map_name}.gltf")).is_file()
        && dir.join(format!("{map_name}_breakables.json")).is_file()
        && std::fs::read_to_string(dir.join(STAMP_FILE)).is_ok_and(|s| s == stamp)
    {
        return Ok(result(false));
    }

    // Export into a fresh staging folder, then swap it in, so an interrupted
    // export never leaves a half-written map that looks valid.
    let staging = cache_root.join(format!(".{map_name}.partial"));
    if staging.exists() {
        std::fs::remove_dir_all(&staging)?;
    }
    std::fs::create_dir_all(&staging)?;

    let output = Command::new(exporter)
        .arg("-i")
        .arg(&vpk)
        .args(["-f", &format!("maps/{map_name}.vmap_c")])
        .arg("-o")
        .arg(staging.join(format!("{map_name}.gltf")))
        .args(["--gltf_export_format", "gltf", "--gltf_textures_adapt", "--gltf_export_extras", "--threads"])
        .arg(std::thread::available_parallelism().map_or(4, |n| n.get()).to_string())
        .output()?;
    let log = format!(
        "{}{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    std::fs::write(staging.join("export.log"), &log)?;
    if !output.status.success() || !staging.join(format!("{map_name}.gltf")).is_file() {
        let tail: Vec<&str> = log.lines().rev().take(8).collect();
        return Err(AssetError::ExportFailed {
            status: output.status.to_string(),
            log_tail: tail.into_iter().rev().collect::<Vec<_>>().join("\n"),
        });
    }
    let vents = read_entity_lump(exporter, &vpk, map_name, &staging)?;
    let height_report = crate::gltf_cleanup::prepare_map(
        &staging.join(format!("{map_name}.gltf")),
        normal_strength,
        &staging.join(format!("{map_name}_breakables.json")),
        &vents,
    )?;
    use std::io::Write as _;
    std::fs::OpenOptions::new().append(true).open(staging.join("export.log"))?
        .write_all(format!("\n{height_report}").as_bytes())?;
    std::fs::write(
        staging.join(format!("{map_name}_lights.json")),
        serde_json::to_vec_pretty(&crate::lights::parse_lights(&vents)).map_err(std::io::Error::other)?,
    )?;
    std::fs::write(staging.join(STAMP_FILE), &stamp)?;

    let replace = || -> std::io::Result<()> {
        if dir.exists() {
            std::fs::remove_dir_all(&dir)?;
        }
        std::fs::rename(&staging, &dir)
    };
    replace().map_err(|e| {
        std::io::Error::new(
            e.kind(),
            format!("cannot replace {} ({e}); is the C2U renderer still open? Close it and retry", dir.display()),
        )
    })?;
    Ok(result(true))
}

/// Decompiles the entity lump once for light fixtures and breakable entity outputs.
fn read_entity_lump(exporter: &Path, vpk: &Path, map_name: &str, staging: &Path) -> Result<String, AssetError> {
    // No leading dot: the exporter (.NET) would read ".entities" as a file extension
    // and write a file instead of a folder.
    let ents_dir = staging.join("entities_tmp");
    let output = Command::new(exporter)
        .arg("-i")
        .arg(vpk)
        .args(["-f", &format!("maps/{map_name}/entities/default_ents.vents_c"), "-d", "-o"])
        .arg(&ents_dir)
        .output()?;
    let vents = ents_dir.join("maps").join(map_name).join("entities").join("default_ents.vents");
    let text = if output.status.success() {
        std::fs::read_to_string(&vents).unwrap_or_default()
    } else {
        String::new()
    };
    let _ = std::fs::remove_dir_all(&ents_dir);
    Ok(text)
}

/// Identifies what an export was made from: game build, map VPK and exporter.
fn cache_stamp(cs2: &Cs2Install, vpk: &Path, exporter: &Path, normal_strength: f32) -> Result<String, AssetError> {
    let file_id = |p: &Path| -> Result<String, AssetError> {
        let m = std::fs::metadata(p)?;
        let mtime = m.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs());
        Ok(format!("{}:{mtime}", m.len()))
    };
    Ok(format!(
        "settings={EXPORT_SETTINGS_VERSION}\nnormal_strength={normal_strength}\nbuild={}\nvpk={}\nexporter={}\n",
        cs2.build_id().unwrap_or_default(),
        file_id(vpk)?,
        file_id(exporter)?,
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_path_like_map_names() {
        let cs2 = Cs2Install { root: PathBuf::from("Z:/nowhere") };
        for bad in ["", "../de_mirage", "de mirage", "maps/de_dust2", "de_mirage.vpk"] {
            assert!(
                matches!(export_map(&cs2, Path::new("x.exe"), bad, Path::new("Z:/c"), false), Err(AssetError::BadMapName(_))),
                "{bad:?}"
            );
        }
    }

    #[test]
    fn missing_map_is_reported() {
        let cs2 = Cs2Install { root: PathBuf::from("Z:/nowhere") };
        assert!(matches!(
            export_map(&cs2, Path::new("x.exe"), "de_nothere", Path::new("Z:/c"), false),
            Err(AssetError::MapNotFound(..))
        ));
    }
}
