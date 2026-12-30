//! Exports locally referenced first-person viewmodel clips.

use crate::Cs2Install;
use crate::weapon_export::canonical_name;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::UNIX_EPOCH;

const GRAPH_FOLDER: &str = "animation/graphs/viewmodel";
const CLIP_FOLDER: &str = "animation/anims/viewmodel/";

#[derive(Default, Serialize, Deserialize)]
struct Manifest {
    version: u32,
    stamp: String,
    weapons: BTreeMap<String, Inspect>,
}

#[derive(Serialize, Deserialize)]
struct Inspect {
    gltf: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    idle_gltf: Option<String>,
    // An empty map records that the action graphs were checked for this cache stamp.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    actions: Option<BTreeMap<String, String>>,
}

/// Returns which requested weapons had no usable, original local inspect clip.
pub fn export_weapon_inspects(
    cs2: &Cs2Install,
    viewer: &Path,
    cache: &Path,
    names: &[String],
    force: bool,
) -> io::Result<Vec<String>> {
    let vpk = cs2.csgo_dir().join("pak01_dir.vpk");
    let command = || {
        let mut cmd = Command::new(viewer);
        cmd.arg("-i").arg(&vpk);
        cmd
    };
    let stamp = |file: &Path| -> io::Result<String> {
        let meta = fs::metadata(file)?;
        let modified = meta
            .modified()?
            .duration_since(UNIX_EPOCH)
            .map_err(io::Error::other)?;
        Ok(format!("{}:{}", meta.len(), modified.as_nanos()))
    };
    let stamp = format!(
        "viewmodel-actions-v4|{}|{}|{}",
        cs2.build_id().unwrap_or_default(),
        stamp(&vpk)?,
        stamp(viewer)?
    );
    let inspect_dir = cache.join("inspect");
    fs::create_dir_all(&inspect_dir)?;
    let lock = fs::OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(false)
        .open(inspect_dir.join(".lock"))?;
    lock.lock()?;
    let manifest_path = inspect_dir.join("manifest.json");
    let mut manifest = fs::read(&manifest_path)
        .ok()
        .and_then(|bytes| serde_json::from_slice::<Manifest>(&bytes).ok())
        .filter(|m| m.version == 1 && m.stamp == stamp)
        .unwrap_or(Manifest {
            version: 1,
            stamp,
            ..Default::default()
        });
    let resources = command()
        .args([
            "-l",
            "-e",
            "vnmclip_c,vnmgraph_c",
            "-f",
            "animation/anims/viewmodel/*,animation/graphs/viewmodel/*",
        ])
        .output()?;
    if !resources.status.success() {
        return Err(io::Error::other(
            "could not list local CS2 viewmodel animations",
        ));
    }
    let text = String::from_utf8_lossy(&resources.stdout);
    let resources: BTreeSet<_> = text
        .lines()
        .filter_map(|line| line.split_once(" CRC:").map(|(path, _)| path))
        .collect();
    let names: BTreeSet<_> = names
        .iter()
        .map(|name| canonical_name(name))
        .filter(|name| !name.is_empty())
        .collect();
    let mut skipped = Vec::new();
    for key in names {
        let graph_key = viewmodel_graph_key(&key);
        let expects_fire = key.starts_with("knife")
            || key == "bayonet"
            || matches!(
                graph_key,
                "c4" | "he_grenade"
                    | "flashbang_grenade"
                    | "incendiary_grenade"
                    | "smoke_grenade"
                    | "decoy_grenade"
                    | "molotov"
            );
        if !force
            && manifest.weapons.get(&key).is_some_and(|entry| {
                valid_entry(cache, entry)
                    && (!expects_fire
                        || entry
                            .actions
                            .as_ref()
                            .is_some_and(|actions| actions.contains_key("fire")))
            })
        {
            continue;
        }
        let graph = find_action_graph(&resources, graph_key, &command, &inspect_dir)?;
        let Some((clip, idle)) = find_clip(&resources, &key, graph_key, &command, &inspect_dir)?
        else {
            skipped.push(key);
            continue;
        };
        let dir = inspect_dir.join(&key);
        fs::create_dir_all(&dir)?;
        let output = dir.join("inspect.gltf");
        if !export_clip(&command, &clip, &output)? {
            skipped.push(key);
            continue;
        }
        let idle = graph
            .as_deref()
            .and_then(|graph| {
                let (folder, _) = clip.rsplit_once('/')?;
                graph_clips(graph, &resources).find(|path| {
                    path.rsplit_once('/').is_some_and(|(clip_folder, name)| {
                        clip_folder == folder
                            && (name.starts_with("idle_") || name.starts_with("idle1_"))
                            && !name.starts_with("idle_slide_back_")
                    })
                })
            })
            .or(idle);
        let Some(idle) = idle else {
            skipped.push(key);
            continue;
        };
        let idle_output = dir.join("idle.gltf");
        if !export_clip(&command, &idle, &idle_output)? {
            skipped.push(key);
            continue;
        }
        let mut actions = BTreeMap::new();
        // The graph's Draw state pairs lookat01_<weapon> with lookat01_draw_<weapon>.
        if let Some((folder, name)) = clip.rsplit_once('/') {
            if let Some((variation, suffix)) = name.split_once('_') {
                let draw_inspect = format!("{folder}/{variation}_draw_{suffix}");
                if resources.contains(draw_inspect.as_str()) {
                    if let Some(skeleton) = clip_skeleton(&idle_output) {
                        if export_action(&command, &draw_inspect, &dir, "inspect_draw", &skeleton)? {
                            actions.insert("inspect_draw".to_owned(), format!("inspect/{key}/inspect_draw.gltf"));
                        }
                    }
                }
            }
        }
        if let Some((graph, skeleton)) = graph.as_deref().zip(clip_skeleton(&idle_output)) {
            for (action, resource) in action_clips(graph, &resources, &idle) {
                if export_action(&command, &resource, &dir, action, &skeleton)? {
                    actions.insert(action.to_owned(), format!("inspect/{key}/{action}.gltf"));
                }
            }
        }
        manifest.weapons.insert(
            key.clone(),
            Inspect {
                gltf: format!("inspect/{key}/inspect.gltf"),
                idle_gltf: Some(format!("inspect/{key}/idle.gltf")),
                actions: Some(actions),
            },
        );
    }
    let temp = inspect_dir.join(".manifest.tmp");
    fs::write(
        &temp,
        serde_json::to_vec_pretty(&manifest).map_err(io::Error::other)?,
    )?;
    fs::rename(temp, manifest_path)?;
    Ok(skipped)
}

fn viewmodel_graph_key(key: &str) -> &str {
    match key {
        "m4a1" => "m4a4",
        "usp_silencer" => "usp",
        "m4a1_silencer" => "m4a1s",
        "fiveseven" => "five_seven",
        "galilar" => "galil",
        "knife" => "knife_default_ct",
        "knife_t" => "knife_default_t",
        "knife_survival_bowie" => "knife_bowie",
        "knife_m9_bayonet" => "knife_m9",
        "knife_gypsy_jackknife" => "knife_navajo",
        "knife_widowmaker" => "knife_talon",
        "bayonet" => "knife_bayonet",
        "hegrenade" => "he_grenade",
        "flashbang" => "flashbang_grenade",
        "incgrenade" => "incendiary_grenade",
        "smokegrenade" => "smoke_grenade",
        "decoy" => "decoy_grenade",
        other => other,
    }
}

fn find_clip(
    resources: &BTreeSet<&str>,
    key: &str,
    graph_key: &str,
    command: &impl Fn() -> Command,
    work: &Path,
) -> io::Result<Option<(String, Option<String>)>> {
    let shared = format!("{GRAPH_FOLDER}/viewmodel_inspects.vnmgraph+{graph_key}.vnmgraph_c");
    let dedicated = format!("{GRAPH_FOLDER}/viewmodel_{graph_key}.vnmgraph_c");
    let mut clip = None;
    for graph in [shared, dedicated] {
        let Some(graph_text) = read_graph(resources, &graph, command, work)? else {
            continue;
        };
        clip = graph_clips(&graph_text, resources)
            .filter(|path| {
                path.rsplit('/').next().is_some_and(|name| {
                    name.starts_with("lookat")
                        && !["_draw_", "_transfix", "_cancel"]
                            .iter()
                            .any(|tag| name.contains(tag))
                })
            })
            .min();
        if clip.is_some() {
            break;
        }
    }
    let look_name = match key {
        "ak47" => "ak",
        "glock" => "glock",
        "hkp2000" => "hkp",
        "usp_silencer" => "pistol",
        "m4a1" | "m4a1_silencer" => "m4a4",
        "galilar" => "galilar",
        "knife" => "knife",
        "knife_t" => "default_t",
        "knife_survival_bowie" => "bowie",
        "knife_m9_bayonet" => "m9",
        "knife_gypsy_jackknife" => "navaja",
        "knife_widowmaker" => "talon",
        "incgrenade" => "incendiary",
        "smokegrenade" => "smoke",
        other => other.strip_prefix("knife_").unwrap_or(other),
    };
    if clip.is_none() {
        let suffix = format!("/lookat01_{look_name}.vnmclip_c");
        clip = resources
            .iter()
            .find(|p| p.starts_with(CLIP_FOLDER) && p.ends_with(&suffix))
            .map(|p| (*p).to_owned());
    }
    let Some(clip) = clip else { return Ok(None) };
    let (folder, name) = clip.rsplit_once('/').unwrap();
    let idle_name = name.split_once('_').map(|(_, name)| name).unwrap_or(name);
    let idle = format!("{folder}/idle_{idle_name}");
    let idle = resources
        .contains(idle.as_str())
        .then_some(idle)
        .or_else(|| {
            let prefix = format!("{folder}/idle_");
            resources
                .iter()
                .find(|path| path.starts_with(&prefix) && !path.contains("slide_back"))
                .map(|path| (*path).to_owned())
        });
    Ok(Some((clip, idle)))
}

fn find_action_graph(
    resources: &BTreeSet<&str>,
    graph_key: &str,
    command: &impl Fn() -> Command,
    work: &Path,
) -> io::Result<Option<String>> {
    let graph = match graph_key {
        "cz75a" => "viewmodel_gun_cz75".to_owned(),
        "elite" => "viewmodel_gun_elites".to_owned(),
        "revolver" => "viewmodel_gun_revolver".to_owned(),
        "knife_butterfly" | "knife_karambit" | "knife_talon" => format!("viewmodel_{graph_key}"),
        "he_grenade" => "viewmodel_grenade.vnmgraph+he".to_owned(),
        "flashbang_grenade" => "viewmodel_grenade.vnmgraph+flash".to_owned(),
        "incendiary_grenade" => "viewmodel_grenade.vnmgraph+incendiary".to_owned(),
        "smoke_grenade" => "viewmodel_grenade.vnmgraph+smoke".to_owned(),
        "decoy_grenade" => "viewmodel_grenade.vnmgraph+decoy".to_owned(),
        "molotov" => "viewmodel_grenade.vnmgraph+molotov".to_owned(),
        "c4" | "healthshot" => "viewmodel".to_owned(),
        other if other.starts_with("knife_") => format!("viewmodel_knife.vnmgraph+{}", &other[6..]),
        other => format!("viewmodel_gun.vnmgraph+{other}"),
    };
    read_graph(
        resources,
        &format!("{GRAPH_FOLDER}/{graph}.vnmgraph_c"),
        command,
        work,
    )
}

fn read_graph(
    resources: &BTreeSet<&str>,
    resource: &str,
    command: &impl Fn() -> Command,
    work: &Path,
) -> io::Result<Option<String>> {
    if !resources.contains(resource) {
        return Ok(None);
    }
    let result = command()
        .args(["-f", resource, "-d", "-o"])
        .arg(work)
        .output()?;
    Ok(result
        .status
        .success()
        .then(|| fs::read_to_string(work.join(resource.trim_end_matches("_c"))).ok())
        .flatten())
}

fn graph_clips<'a>(
    graph: &'a str,
    resources: &'a BTreeSet<&str>,
) -> impl Iterator<Item = String> + 'a {
    graph
        .lines()
        .filter_map(|line| line.trim().strip_prefix("m_clip = \""))
        .filter_map(|path| path.strip_suffix('"'))
        .filter(|path| path.starts_with(CLIP_FOLDER) && path.ends_with(".vnmclip"))
        .map(|path| format!("{path}_c"))
        .filter(|path| resources.contains(path.as_str()))
}

fn action_clips(
    graph: &str,
    resources: &BTreeSet<&str>,
    idle: &str,
) -> BTreeMap<&'static str, String> {
    let Some((folder, idle_name)) = idle.rsplit_once('/') else {
        return BTreeMap::new();
    };
    let Some((_, suffix)) = idle_name.split_once('_') else {
        return BTreeMap::new();
    };
    let clips: BTreeSet<_> = graph_clips(graph, resources).collect();
    // Use the graph's ordinary action variants. The ironsight fidget is an AnimationPose
    // source in the AUG and SG 553 graphs, which sample its first frame for the aimed pose.
    let fire_stems = if folder == "animation/anims/viewmodel/equipment/c4" {
        &["plant"][..]
    } else if folder.starts_with("animation/anims/viewmodel/grenade/") {
        &["throw_overhand"][..]
    } else {
        &["shoot1", "shoot", "light_miss1", "light_hit1", "light_miss", "light_hit"][..]
    };
    [
        ("fire", fire_stems),
        ("reload", &["reload"][..]),
        ("reload_empty", &["reload_empty"][..]),
        ("draw", &["draw", "draw1"][..]),
        ("move", &["run", "walk", "move"][..]),
        ("scope", &["ironsight_fidget"][..]),
    ]
    .into_iter()
    .filter_map(|(action, stems)| {
        let resource = stems
            .iter()
            .map(|stem| format!("{folder}/{stem}_{suffix}"))
            .find(|path| clips.contains(path))?;
        Some((action, resource))
    })
    .collect()
}

fn export_clip(command: &impl Fn() -> Command, resource: &str, path: &Path) -> io::Result<bool> {
    let output = command()
        .args(["-f", resource, "-o"])
        .arg(path)
        .args(["--gltf_export_format", "gltf", "--gltf_export_animations"])
        .output()?;
    Ok(output.status.success() && valid_clip(path))
}

type Skeleton = BTreeMap<String, String>;

fn export_action(
    command: &impl Fn() -> Command,
    resource: &str,
    dir: &Path,
    action: &str,
    skeleton: &Skeleton,
) -> io::Result<bool> {
    let stage = dir.join(".action-export");
    fs::create_dir_all(&stage)?;
    let filename = format!("{action}.gltf");
    let file = stage.join(&filename);
    let result = (|| {
        if !export_clip(command, resource, &file)? {
            return Ok(false);
        }
        let Some(doc) = read_clip(&file) else {
            return Ok(false);
        };
        let expected = resource.trim_end_matches(".vnmclip_c");
        let actual = doc["animations"][0]["name"]
            .as_str()
            .unwrap_or_default()
            .replace('\\', "/");
        if actual != expected || skeleton_from_clip(&doc).as_ref() != Some(skeleton) {
            return Ok(false);
        }
        if action != "scope"
            && !doc["animations"][0]["samplers"]
                .as_array()
                .is_some_and(|samplers| {
                    samplers.iter().any(|sampler| {
                        sampler["input"].as_u64().is_some_and(|index| {
                            doc["accessors"][index as usize]["max"][0]
                                .as_f64()
                                .is_some_and(|time| time > 0.0)
                        })
                    })
                })
        {
            return Ok(false);
        }
        for buffer in doc["buffers"].as_array().unwrap() {
            let name = buffer["uri"].as_str().unwrap();
            fs::rename(stage.join(name), dir.join(name))?;
        }
        fs::rename(&file, dir.join(filename))?;
        Ok(true)
    })();
    fs::remove_dir_all(&stage)?;
    result
}

fn valid_entry(cache: &Path, entry: &Inspect) -> bool {
    let Some(actions) = &entry.actions else {
        return false;
    };
    let Some(idle) = &entry.idle_gltf else {
        return false;
    };
    if !valid_clip(&cache.join(&entry.gltf)) {
        return false;
    }
    let idle = cache.join(idle);
    if actions.is_empty() {
        return valid_clip(&idle);
    }
    clip_skeleton(&idle).is_some_and(|skeleton| {
        actions
            .values()
            .all(|path| clip_skeleton(&cache.join(path)).as_ref() == Some(&skeleton))
    })
}

fn clip_skeleton(path: &Path) -> Option<Skeleton> {
    skeleton_from_clip(&read_clip(path)?)
}

fn skeleton_from_clip(doc: &Value) -> Option<Skeleton> {
    let nodes = doc["nodes"].as_array()?;
    let mut parents = vec![""; nodes.len()];
    for node in nodes {
        if let Some(children) = node["children"].as_array() {
            for child in children {
                *parents.get_mut(child.as_u64()? as usize)? =
                    node["name"].as_str().unwrap_or_default();
            }
        }
    }
    let mut skeleton = BTreeMap::new();
    for skin in doc["skins"].as_array()? {
        for joint in skin["joints"].as_array()? {
            let joint = joint.as_u64()? as usize;
            let name = nodes.get(joint)?["name"].as_str()?;
            if skeleton
                .insert(name.to_owned(), parents[joint].to_owned())
                .is_some()
            {
                return None;
            }
        }
    }
    let targets: BTreeSet<_> = doc["animations"][0]["channels"]
        .as_array()?
        .iter()
        .filter_map(|channel| {
            let target = &channel["target"];
            Some((
                nodes.get(target["node"].as_u64()? as usize)?["name"].as_str()?,
                target["path"].as_str()?,
            ))
        })
        .collect();
    ["wpn", "hand_L", "hand_R", "weapon"]
        .iter()
        .all(|name| {
            skeleton.contains_key(*name)
                && targets.contains(&(*name, "rotation"))
                && targets.contains(&(*name, "translation"))
        })
        .then_some(skeleton)
}

fn valid_clip(path: &Path) -> bool {
    read_clip(path).is_some()
}

fn read_clip(path: &Path) -> Option<Value> {
    let doc: Value = fs::read(path)
        .ok()
        .and_then(|bytes| serde_json::from_slice(&bytes).ok())?;
    let dir = path.parent()?;
    (doc["animations"]
        .as_array()
        .is_some_and(|animations| !animations.is_empty())
        && doc["buffers"].as_array().is_some_and(|buffers| {
            !buffers.is_empty()
                && buffers.iter().all(|buffer| {
                    buffer["uri"]
                        .as_str()
                        .filter(|uri| !uri.contains('/') && !uri.contains('\\'))
                        .is_some_and(|uri| {
                            fs::metadata(dir.join(PathBuf::from(uri))).is_ok_and(|meta| {
                                meta.len() >= buffer["byteLength"].as_u64().unwrap_or(u64::MAX)
                            })
                        })
                })
        }))
    .then_some(doc)
}
