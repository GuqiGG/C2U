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
    #[error("not implemented yet: {0}")]
    NotImplemented(&'static str),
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

/// Exports a map's geometry and materials to glTF for the UE5 importer.
///
/// Planned: drive the Source2Viewer (ValveResourceFormat) CLI on the map VPK.
pub fn export_map(_cs2: &Cs2Install, _map_name: &str, _out_dir: &Path) -> Result<PathBuf, AssetError> {
    Err(AssetError::NotImplemented("map export via Source2Viewer CLI"))
}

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
