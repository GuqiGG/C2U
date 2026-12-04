//! Locating the user's own CS2 install and (later) extracting assets from it.
//!
//! C2U never ships Valve assets: maps, models and textures are always read from
//! the copy of CS2 installed on the user's machine.

use std::path::{Path, PathBuf};

/// Steam app id of Counter-Strike 2.
pub const CS2_APP_ID: u32 = 730;
/// Install folder name under `steamapps/common` (kept from the CS:GO days).
pub const CS2_FOLDER: &str = "Counter-Strike Global Offensive";

#[derive(Debug, thiserror::Error)]
pub enum AssetError {
    #[error("Steam installation not found")]
    SteamNotFound,
    #[error("CS2 not found in any Steam library (looked in: {0:?})")]
    Cs2NotFound(Vec<PathBuf>),
    #[error("CS2 is registered in Steam library {0:?} but its game files are missing; the download/install has not finished")]
    Cs2Incomplete(PathBuf),
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
    #[error("invalid map name {0:?} (expected letters, digits and underscores, e.g. de_mirage)")]
    BadMapName(String),
    #[error("invalid player agent model path {0:?} (expected agents/models/<faction>/<agent>.vmdl)")]
    BadAgentPath(String),
    #[error("agent export failed for {resource}: {details}")]
    AgentExportFailed { resource: String, details: String },
    #[error("normal strength must be finite and non-negative, got {0}")]
    BadNormalStrength(f32),
    #[error("map {0:?} not found in {1:?}")]
    MapNotFound(String, PathBuf),
    #[error("Source2Viewer-CLI.exe not found (set C2U_SOURCE2VIEWER or run scripts/fetch_tools.ps1)")]
    ExporterNotFound,
    #[error("map export failed ({status}): {log_tail}")]
    ExportFailed { status: String, log_tail: String },
}

/// A CS2 installation on disk.
#[derive(Debug, Clone)]
pub struct Cs2Install {
    /// `.../steamapps/common/Counter-Strike Global Offensive`
    pub root: PathBuf,
}

impl Cs2Install {
    /// `game/csgo`, where the VPKs live.
    pub fn csgo_dir(&self) -> PathBuf {
        self.root.join("game").join("csgo")
    }

    pub fn maps_dir(&self) -> PathBuf {
        self.csgo_dir().join("maps")
    }

    /// Map names (`de_mirage`, …) for which a `<name>.vpk` exists.
    pub fn list_maps(&self) -> Result<Vec<String>, AssetError> {
        let mut maps: Vec<String> = std::fs::read_dir(self.maps_dir())?
            .filter_map(|e| e.ok())
            .map(|e| e.path())
            .filter(|p| p.extension().is_some_and(|x| x.eq_ignore_ascii_case("vpk")))
            .filter_map(|p| p.file_stem().map(|s| s.to_string_lossy().into_owned()))
            // Skip the `_vanity` / `_dir` style helper packs.
            .filter(|n| !n.ends_with("_vanity") && !n.ends_with("_dir"))
            .collect();
        maps.sort();
        Ok(maps)
    }

    /// Path to a map's VPK, if present.
    pub fn map_vpk(&self, map_name: &str) -> Option<PathBuf> {
        let p = self.maps_dir().join(format!("{map_name}.vpk"));
        p.is_file().then_some(p)
    }

    fn looks_valid(root: &Path) -> bool {
        root.join("game").join("csgo").join("pak01_dir.vpk").is_file()
    }

    /// Steam build id of the installed game (changes with every CS2 update).
    pub fn build_id(&self) -> Option<String> {
        // root = <library>/steamapps/common/<CS2_FOLDER>
        let manifest = self.root.parent()?.parent()?.join(format!("appmanifest_{CS2_APP_ID}.acf"));
        let text = std::fs::read_to_string(manifest).ok()?;
        text.lines().find_map(|line| {
            let rest = line.trim().strip_prefix("\"buildid\"")?;
            Some(rest.trim().trim_matches('"').to_string())
        })
    }
}

/// Finds CS2 by reading Steam's library list.
pub fn find_cs2() -> Result<Cs2Install, AssetError> {
    let steam = find_steam().ok_or(AssetError::SteamNotFound)?;
    let libraries = steam_libraries(&steam);
    let mut incomplete = None;
    for lib in &libraries {
        let root = lib.join("steamapps").join("common").join(CS2_FOLDER);
        if Cs2Install::looks_valid(&root) {
            return Ok(Cs2Install { root });
        }
        let manifest = lib.join("steamapps").join(format!("appmanifest_{CS2_APP_ID}.acf"));
        if manifest.is_file() {
            incomplete.get_or_insert_with(|| lib.clone());
        }
    }
    Err(match incomplete {
        Some(lib) => AssetError::Cs2Incomplete(lib),
        None => AssetError::Cs2NotFound(libraries),
    })
}

/// Steam's install directory.
pub fn find_steam() -> Option<PathBuf> {
    #[cfg(windows)]
    {
        use winreg::RegKey;
        use winreg::enums::HKEY_CURRENT_USER;
        if let Ok(key) = RegKey::predef(HKEY_CURRENT_USER).open_subkey(r"Software\Valve\Steam") {
            if let Ok(path) = key.get_value::<String, _>("SteamPath") {
                // Steam stores it with forward slashes ("d:/steam").
                let p = PathBuf::from(path.replace('/', "\\"));
                if p.is_dir() {
                    return Some(p);
                }
            }
        }
    }
    [
        r"C:\Program Files (x86)\Steam",
        r"C:\Program Files\Steam",
    ]
    .iter()
    .map(PathBuf::from)
    .find(|p| p.is_dir())
}

/// All Steam library folders, the main install first.
pub fn steam_libraries(steam: &Path) -> Vec<PathBuf> {
    let mut libs = vec![steam.to_path_buf()];
    let vdf = steam.join("steamapps").join("libraryfolders.vdf");
    if let Ok(text) = std::fs::read_to_string(vdf) {
        for p in parse_library_paths(&text) {
            if !libs.iter().any(|l| same_path(l, &p)) {
                libs.push(p);
            }
        }
    }
    libs
}

/// Pulls every `"path"  "<dir>"` entry out of `libraryfolders.vdf`.
fn parse_library_paths(vdf: &str) -> Vec<PathBuf> {
    vdf.lines()
        .filter_map(|line| {
            let line = line.trim();
            let rest = line.strip_prefix("\"path\"")?;
            let value = rest.trim().strip_prefix('"')?.strip_suffix('"')?;
            Some(PathBuf::from(value.replace("\\\\", "\\")))
        })
        .collect()
}

fn same_path(a: &Path, b: &Path) -> bool {
    let norm = |p: &Path| p.to_string_lossy().replace('/', "\\").trim_end_matches('\\').to_lowercase();
    norm(a) == norm(b)
}

mod agent_export;
mod agent_items;
mod glove_export;
pub use glove_export::export_glove_variant;
mod inspect_export;
mod locomotion_export;
pub use locomotion_export::{default_locomotion_cache_root, export_locomotion};
mod weapon_audio;
pub use weapon_audio::{WeaponAudioReport, export_weapon_audio};
mod weapon_export;
pub use inspect_export::export_weapon_inspects;
mod weapon_skin;
pub use weapon_export::{WeaponExportReport, WeaponRequest, WeaponSkin, default_weapon_cache_root, export_weapons};
pub use agent_export::{AgentExporter, AgentManifest, AgentModel, default_agent_cache_root};

mod breakables;
pub mod gltf_cleanup;
pub mod lights;
pub mod map_export;
mod height_maps;
mod normal_integration;
mod normal_maps;
pub use map_export::{
    DEFAULT_NORMAL_STRENGTH, MapExport, default_cache_root, export_map,
    export_map_with_normal_strength, find_source2viewer,
};

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_libraryfolders_vdf() {
        let vdf = r#"
"libraryfolders"
{
	"0"
	{
		"path"		"C:\\Program Files (x86)\\Steam"
		"apps"
		{
			"228980"		"0"
		}
	}
	"1"
	{
		"path"		"D:\\SteamLibrary"
		"apps"
		{
			"730"		"38000000000"
		}
	}
}
"#;
        assert_eq!(
            parse_library_paths(vdf),
            vec![PathBuf::from(r"C:\Program Files (x86)\Steam"), PathBuf::from(r"D:\SteamLibrary")]
        );
    }

    #[test]
    fn same_path_ignores_case_and_slashes() {
        assert!(same_path(Path::new("c:/program files (x86)/steam/"), Path::new(r"C:\Program Files (x86)\Steam")));
    }
}
