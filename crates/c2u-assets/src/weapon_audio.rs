//! Export the firing sounds referenced by the installed CS2 weapon and sound event tables.

use crate::weapon_export::{canonical_name, invalid_data, local_path};
use crate::{AssetError, Cs2Install};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::hash::{DefaultHasher, Hash, Hasher};
use std::io;
use std::path::{Path, PathBuf};
use std::process::Command;

const VERSION: u32 = 1;
const WEAPON_TABLE: &str = "scripts/weapons.vdata";
const EVENT_TABLE: &str = "soundevents/game_sounds_weapons.vsndevts";

#[derive(Debug)]
pub struct WeaponAudioReport {
    pub manifest: PathBuf,
    pub exported: usize,
    pub reused: usize,
    pub skipped: Vec<String>,
}

#[derive(Default, Serialize, Deserialize)]
struct Manifest {
    version: u32,
    stamp: String,
    weapons: BTreeMap<String, WeaponAudio>,
}

#[derive(Serialize, Deserialize)]
struct WeaponAudio {
    normal: Vec<Layer>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    silenced: Vec<Layer>,
}

#[derive(Clone, Serialize, Deserialize)]
struct Layer {
    event: String,
    volume: f32,
    pitch: f32,
    pitch_random: [f32; 2],
    distance_curve: Vec<[f32; 2]>,
    tracks: Vec<Vec<Sample>>,
}

#[derive(Clone, Serialize, Deserialize)]
struct Sample {
    source: String,
    wav: String,
}

#[derive(Clone, Copy)]
struct WeaponEvents<'a> {
    normal: &'a str,
    silenced: Option<&'a str>,
}

/// Pass None for all firearms. The manifest and WAV files live below the weapon cache.
pub fn export_weapon_audio(
    cs2: &Cs2Install,
    viewer: &Path,
    weapon_cache: &Path,
    names: Option<&[String]>,
    force: bool,
) -> Result<WeaponAudioReport, AssetError> {
    let root = weapon_cache.join("shot-audio");
    fs::create_dir_all(&root)?;
    let lock = fs::OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(false)
        .open(root.join(".export.lock"))?;
    lock.lock()?;

    let game = cs2.csgo_dir();
    let vpk = game.join("pak01_dir.vpk");
    let mut hasher = DefaultHasher::new();
    VERSION.hash(&mut hasher);
    cs2.build_id().hash(&mut hasher);
    for path in [&vpk, viewer] {
        let metadata = fs::metadata(path)?;
        path.canonicalize()?.hash(&mut hasher);
        metadata.len().hash(&mut hasher);
        metadata.modified()?.hash(&mut hasher);
    }
    let stamp = format!("{:016x}", hasher.finish());
    let manifest_path = root.join("manifest.json");
    let mut manifest = fs::read(&manifest_path)
        .ok()
        .and_then(|bytes| serde_json::from_slice::<Manifest>(&bytes).ok())
        .filter(|m| m.version == VERSION && m.stamp == stamp)
        .unwrap_or_else(|| Manifest {
            version: VERSION,
            stamp: stamp.clone(),
            ..Manifest::default()
        });
    let mut report = WeaponAudioReport {
        manifest: manifest_path,
        exported: 0,
        reused: 0,
        skipped: Vec::new(),
    };
    let wanted: Option<BTreeSet<_>> =
        names.map(|names| names.iter().map(|name| canonical_name(name)).collect());

    // Publish validated WAVs before publishing the manifest. The export lock also guards staging.
    let staging = root.join("staging");
    if staging.is_dir() {
        fs::remove_dir_all(&staging)?;
    }
    fs::create_dir(&staging)?;
    export_resources(
        viewer,
        &game,
        &vpk,
        &staging,
        &[format!("{WEAPON_TABLE}_c"), format!("{EVENT_TABLE}_c")],
    )?;
    let weapons_text = fs::read_to_string(staging.join(WEAPON_TABLE))?;
    let events_text = fs::read_to_string(staging.join(EVENT_TABLE))?;
    let weapons = read_weapon_events(&weapons_text);
    let events = read_sound_events(&events_text, &stamp);
    if weapons.is_empty() || events.is_empty() {
        return Err(invalid_data("no firing definitions found in the local CS2 tables").into());
    }

    let mut pending = BTreeMap::new();
    let mut sources = BTreeSet::new();
    for (name, fire) in &weapons {
        if wanted
            .as_ref()
            .is_some_and(|wanted| !wanted.contains(*name))
        {
            continue;
        }
        if !force
            && manifest
                .weapons
                .get(*name)
                .is_some_and(|audio| audio.is_cached(&root, fire))
        {
            report.reused += 1;
            continue;
        }
        let audio = WeaponAudio {
            normal: collect_layers(fire.normal, &events),
            silenced: fire
                .silenced
                .map_or_else(Vec::new, |event| collect_layers(event, &events)),
        };
        sources.extend(audio.samples().map(|sample| sample.source.clone()));
        pending.insert(*name, (fire, audio));
    }
    let resources: Vec<_> = sources.iter().map(|source| format!("{source}_c")).collect();
    // Keep Windows command lines bounded.
    for batch in resources.chunks(100) {
        export_resources(viewer, &game, &vpk, &staging, batch)?;
    }
    let valid: BTreeSet<_> = sources
        .iter()
        .filter_map(
            |source| match publish_sample(&staging, &root, &stamp, source) {
                Ok(()) => Some(source.as_str()),
                Err(error) => {
                    report.skipped.push(format!("{source}: {error}"));
                    None
                }
            },
        )
        .collect();
    for (name, (fire, mut audio)) in pending {
        retain_playable(&mut audio.normal, fire.normal, &valid);
        if let Some(silenced) = fire.silenced {
            retain_playable(&mut audio.silenced, silenced, &valid);
        }
        for (event, layers) in [
            (Some(fire.normal), &audio.normal),
            (fire.silenced, &audio.silenced),
        ] {
            if let Some(event) = event.filter(|_| layers.is_empty()) {
                report
                    .skipped
                    .push(format!("{name}: no playable local sample for {event}"));
            }
        }
        if audio.normal.is_empty() && audio.silenced.is_empty() {
            manifest.weapons.remove(name);
        } else {
            manifest.weapons.insert(name.to_owned(), audio);
            report.exported += 1;
        }
    }
    let temporary_manifest = staging.join("manifest.json");
    fs::write(
        &temporary_manifest,
        serde_json::to_vec_pretty(&manifest).map_err(io::Error::other)?,
    )?;
    fs::rename(temporary_manifest, &report.manifest)?;
    fs::remove_dir_all(&staging)?;
    Ok(report)
}

impl WeaponAudio {
    fn samples(&self) -> impl Iterator<Item = &Sample> {
        self.normal
            .iter()
            .chain(&self.silenced)
            .flat_map(|layer| layer.tracks.iter().flatten())
    }

    fn is_cached(&self, root: &Path, fire: &WeaponEvents<'_>) -> bool {
        !self.normal.is_empty()
            && (fire.silenced.is_none() || !self.silenced.is_empty())
            && self.samples().all(|sample| {
                local_path(root, &sample.wav)
                    .ok()
                    .and_then(|path| fs::metadata(path).ok())
                    .is_some_and(|info| info.is_file() && info.len() > 44)
            })
    }
}

fn export_resources(
    viewer: &Path,
    game: &Path,
    vpk: &Path,
    output: &Path,
    resources: &[String],
) -> io::Result<()> {
    let result = Command::new(viewer)
        .arg("--game")
        .arg(game)
        .arg("-i")
        .arg(vpk)
        .args(["-d", "-q", "-f"])
        .arg(resources.join(","))
        .arg("-o")
        .arg(output)
        .output()?;
    if !result.status.success() {
        return Err(io::Error::other(format!(
            "Source2Viewer gunshot export failed ({}): {}{}",
            result.status,
            String::from_utf8_lossy(&result.stdout),
            String::from_utf8_lossy(&result.stderr)
        )));
    }
    Ok(())
}

// Source2Viewer's KV3 printer emits one property per line and indents object members with tabs.
fn properties(text: &str, depth: usize) -> impl Iterator<Item = (&str, &str)> {
    text.lines().filter_map(move |line| {
        let indent = line.bytes().take_while(|&byte| byte == b'\t').count();
        if indent != depth {
            return None;
        }
        let (key, value) = line.trim().split_once('=')?;
        Some((key.trim().trim_matches('"'), value.trim()))
    })
}

fn blocks(text: &str) -> impl Iterator<Item = (&str, &str)> {
    let mut start = 0;
    let mut name = None;
    let mut end = 0;
    text.split_inclusive('\n').filter_map(move |line| {
        let offset = end;
        end += line.len();
        if line.trim_end() == "\t}" {
            return name.take().map(|name| (name, &text[start..offset]));
        }
        if let Some((key, "")) = properties(line, 1).next() {
            name = Some(key);
            start = end;
        }
        None
    })
}

fn read_weapon_events(text: &str) -> BTreeMap<&str, WeaponEvents<'_>> {
    let mut weapons = BTreeMap::new();
    for (name, body) in blocks(text) {
        let Some(name) = name.strip_prefix("weapon_") else {
            continue;
        };
        let fields: BTreeMap<_, _> = properties(body, 2).collect();
        if !matches!(
            fields
                .get("m_WeaponType")
                .map(|value| value.trim_matches('"')),
            Some(
                "WEAPONTYPE_PISTOL"
                    | "WEAPONTYPE_SUBMACHINEGUN"
                    | "WEAPONTYPE_RIFLE"
                    | "WEAPONTYPE_SHOTGUN"
                    | "WEAPONTYPE_SNIPER_RIFLE"
                    | "WEAPONTYPE_MACHINEGUN"
                    | "WEAPONTYPE_TASER"
            )
        ) {
            continue;
        }
        let sounds: BTreeMap<_, _> = properties(body, 3).collect();
        let sound = |key| {
            sounds
                .get(key)
                .and_then(|value| value.strip_prefix("soundevent:"))
                .map(|value| value.trim_matches('"'))
        };
        let Some(normal) = sound("WEAPON_SOUND_SINGLE") else {
            continue;
        };
        let silenced = match fields
            .get("m_eSilencerType")
            .map(|value| value.trim_matches('"'))
        {
            Some("WEAPONSILENCER_DETACHABLE") => sound("WEAPON_SOUND_SPECIAL1"),
            Some("WEAPONSILENCER_INTEGRATED") => sound("WEAPON_SOUND_SPECIAL1").or(Some(normal)),
            _ => None,
        };
        weapons.insert(name, WeaponEvents { normal, silenced });
    }
    weapons
}

fn read_sound_events(text: &str, stamp: &str) -> BTreeMap<String, (Layer, Vec<String>)> {
    blocks(text)
        .map(|(name, body)| {
            let mut fields = BTreeMap::new();
            let mut current = None;
            for line in body.lines() {
                if let Some((key, value)) = properties(line, 2).next() {
                    current = Some(key);
                    fields.insert(key, value.to_owned());
                } else if let Some(key) = current {
                    fields.get_mut(key).unwrap().push_str(line.trim());
                }
            }
            let number = |key, default| {
                fields
                    .get(key)
                    .and_then(|value| value.parse::<f32>().ok())
                    .filter(|value| value.is_finite())
                    .unwrap_or(default)
            };
            let mut children = Vec::new();
            let mut tracks = Vec::new();
            for (key, value) in &fields {
                let strings = || value.split('"').skip(1).step_by(2);
                if key.starts_with("vsnd_files_track_") {
                    let samples: Vec<_> = strings()
                        .filter_map(|source| {
                            let path = source.strip_suffix(".vsnd")?;
                            local_path(Path::new(""), source).ok()?;
                            Some(Sample {
                                source: source.to_owned(),
                                wav: format!("samples/{stamp}/{path}.wav"),
                            })
                        })
                        .collect();
                    if !samples.is_empty() {
                        tracks.push(samples);
                    }
                } else if key.starts_with("soundevent_") {
                    children.extend(strings().map(str::to_owned));
                }
            }
            let distance_curve = fields
                .get("distance_volume_mapping_curve")
                .into_iter()
                .flat_map(|curve| {
                    curve.split('[').filter_map(|row| {
                        let (row, _) = row.split_once(']')?;
                        let mut values = row.split(',');
                        let distance = values.next()?.trim().parse::<f32>().ok()?;
                        let gain = values.next()?.trim().parse::<f32>().ok()?;
                        (distance.is_finite() && distance >= 0.0 && gain.is_finite() && gain >= 0.0)
                            .then_some([distance * 2.54, gain])
                    })
                })
                .collect();
            let layer = Layer {
                event: name.to_owned(),
                volume: number("volume", 1.0),
                pitch: number("pitch", 1.0),
                pitch_random: [
                    number("pitch_random_min", 0.0),
                    number("pitch_random_max", 0.0),
                ],
                distance_curve,
                tracks,
            };
            (name.to_ascii_lowercase(), (layer, children))
        })
        .collect()
}

fn collect_layers(root_event: &str, events: &BTreeMap<String, (Layer, Vec<String>)>) -> Vec<Layer> {
    let mut layers = Vec::new();
    let mut seen = BTreeSet::new();
    let mut next = vec![root_event];
    while let Some(event) = next.pop() {
        let key = event.to_ascii_lowercase();
        if seen.insert(key.clone())
            && let Some((layer, children)) = events.get(&key)
        {
            if !layer.tracks.is_empty() {
                layers.push(layer.clone());
            }
            next.extend(children.iter().rev().map(String::as_str));
        }
    }
    layers
}

fn retain_playable(layers: &mut Vec<Layer>, root_event: &str, valid: &BTreeSet<&str>) {
    for layer in &mut *layers {
        for track in &mut layer.tracks {
            track.retain(|sample| valid.contains(sample.source.as_str()));
        }
        layer.tracks.retain(|track| !track.is_empty());
    }
    layers.retain(|layer| !layer.tracks.is_empty());
    if !layers
        .first()
        .is_some_and(|layer| layer.event.eq_ignore_ascii_case(root_event))
    {
        layers.clear();
    }
}

fn publish_sample(staging: &Path, root: &Path, stamp: &str, source: &str) -> io::Result<()> {
    let wav = format!("{}.wav", source.strip_suffix(".vsnd").unwrap());
    let extracted = local_path(staging, &wav)?;
    let data = fs::read(&extracted)?;
    if !is_pcm16_wav(&data) {
        return Err(invalid_data(
            "Source2Viewer did not produce a playable 16-bit PCM WAV",
        ));
    }
    let target = local_path(root, &format!("samples/{stamp}/{wav}"))?;
    fs::create_dir_all(target.parent().unwrap())?;
    fs::rename(extracted, target)
}

fn is_pcm16_wav(data: &[u8]) -> bool {
    if data.get(..4) != Some(b"RIFF") || data.get(8..12) != Some(b"WAVE") {
        return false;
    }
    let mut chunks = &data[12..];
    let mut channels = 0;
    while let Some(header) = chunks.get(..8) {
        let size = u32::from_le_bytes(header[4..8].try_into().unwrap()) as usize;
        let Some(chunk) = chunks[8..].get(..size) else {
            return false;
        };
        match &header[..4] {
            b"fmt " if size >= 16 => {
                let tag = u16::from_le_bytes([chunk[0], chunk[1]]);
                channels = u16::from_le_bytes([chunk[2], chunk[3]]) as usize;
                let rate = u32::from_le_bytes(chunk[4..8].try_into().unwrap());
                let bits = u16::from_le_bytes([chunk[14], chunk[15]]);
                if tag != 1
                    || !(1..=2).contains(&channels)
                    || !(8000..=192000).contains(&rate)
                    || bits != 16
                {
                    return false;
                }
            }
            b"data" => return channels > 0 && size > 0 && size.is_multiple_of(channels * 2),
            _ => {}
        }
        let Some(next) = chunks[8..].get(size + (size % 2)..) else {
            return false;
        };
        chunks = next;
    }
    false
}
