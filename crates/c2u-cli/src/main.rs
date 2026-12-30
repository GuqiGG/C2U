use anyhow::{Context, Result};
use c2u_assets::{AgentExporter, AgentManifest, AgentModel};
use c2u_scene::Scene;
use clap::{Parser, Subcommand};
use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};
use std::time::Instant;

#[derive(Parser)]
#[command(name = "c2u", version, about = "CS2 demo → Unreal Engine 5 scene converter")]
struct Cli {
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Convert a demo into a C2U scene file.
    Convert {
        /// Input .dem file.
        demo: PathBuf,
        /// Output file: `.c2u` (MessagePack, default) or `.json` (debug).
        /// Defaults to the demo's name with a `.c2u` extension.
        #[arg(short, long)]
        output: Option<PathBuf>,
    },
    /// Print a summary of a demo (map, length, players, events).
    Info {
        /// Input .dem file.
        demo: PathBuf,
    },
    /// Find the local CS2 install and list its maps.
    Locate,
    /// Export the original third-person movement clips from the local CS2 install.
    Locomotion {
        #[arg(long)]
        cache: Option<PathBuf>,
        #[arg(long)]
        force: bool,
    },
    /// Export local CS2 weapon models, animations and original gunshots.
    Weapons {
        scene: Option<PathBuf>,
        #[arg(long)]
        cache: Option<PathBuf>,
        #[arg(long)]
        force: bool,
        /// Prepare original gunshots only.
        #[arg(long)]
        audio_only: bool,
    },
    /// Export one player agent model from the local CS2 install to glTF.
    Agent {
        /// Source 2 model path, e.g. agents/models/ctm_sas/ctm_sas.vmdl.
        model: String,
        /// Cache folder. Defaults to %LOCALAPPDATA%/C2U/agents.
        #[arg(long)]
        cache: Option<PathBuf>,
        /// Re-export even when the model is already cached.
        #[arg(long)]
        force: bool,
    },
    /// Export the player agents referenced by a C2U scene and write its model manifest.
    Agents {
        /// Input .c2u or JSON scene file.
        scene: PathBuf,
        /// Manifest output. Defaults to the scene path with .agents.json appended.
        #[arg(short, long)]
        output: Option<PathBuf>,
        /// Cache folder. Defaults to %LOCALAPPDATA%/C2U/agents.
        #[arg(long)]
        cache: Option<PathBuf>,
        /// Re-export even when the models are already cached.
        #[arg(long)]
        force: bool,
    },
    /// Export a map from the local CS2 install to glTF (cached per game build).
    Map {
        /// Map name, e.g. de_mirage.
        name: String,
        /// Cache folder. Defaults to %LOCALAPPDATA%\C2U\maps.
        #[arg(long)]
        cache: Option<PathBuf>,
        /// Re-export even if an up-to-date export is cached.
        #[arg(long)]
        force: bool,
        /// Multiplier for generated normals (0 preserves the source normals).
        #[arg(long, default_value_t = c2u_assets::DEFAULT_NORMAL_STRENGTH)]
        normal_strength: f32,
    },
}

fn main() -> Result<()> {
    match Cli::parse().command {
        Command::Convert { demo, output } => {
            let output = output.unwrap_or_else(|| demo.with_extension("c2u"));
            let scene = load(&demo)?;
            c2u_scene::write(&scene, &output).with_context(|| format!("writing {}", output.display()))?;
            let size = std::fs::metadata(&output).map(|m| m.len()).unwrap_or(0);
            println!("wrote {} ({:.1} MB)", output.display(), size as f64 / 1e6);
        }
        Command::Info { demo } => print_info(&load(&demo)?),
        Command::Locate => {
            let cs2 = c2u_assets::find_cs2()?;
            println!("CS2: {}", cs2.root.display());
            let maps = cs2.list_maps()?;
            println!("{} maps:", maps.len());
            for m in maps {
                println!("  {m}");
            }
        }
        Command::Locomotion { cache, force } => {
            let cs2 = c2u_assets::find_cs2()?;
            let viewer = c2u_assets::find_source2viewer().ok_or(c2u_assets::AssetError::ExporterNotFound)?;
            let cache = cache.unwrap_or_else(c2u_assets::default_locomotion_cache_root);
            let manifest = c2u_assets::export_locomotion(&cs2, &viewer, &cache, force)?;
            eprintln!("prepared {} original locomotion clips", manifest.sets.values().map(|set| set.len()).sum::<usize>());
            println!("{}", cache.join("manifest.json").display());
        }
        Command::Weapons { scene, cache, force, audio_only } => {
            export_scene_weapons(scene.as_deref(), cache, force, audio_only)?;
        }
        Command::Agent { model, cache, force } => {
            let model = AgentModel::parse(&model)?;
            let (cs2, viewer, cache) = agent_export_environment(cache)?;
            let (file, fresh) = AgentExporter::new(&cs2, &viewer, &cache)?.export(&model, force)?;
            eprintln!("{}", if fresh { "exported agent" } else { "agent is up to date (cached)" });
            println!("{}", file.display());
        }
        Command::Agents { scene, output, cache, force } => {
            let output = output.unwrap_or_else(|| {
                let mut name = scene.as_os_str().to_os_string();
                name.push(".agents.json");
                PathBuf::from(name)
            });
            export_scene_agents(&scene, &output, cache, force)?;
            println!("{}", output.display());
        }
        Command::Map { name, cache, force, normal_strength } => {
            let cs2 = c2u_assets::find_cs2()?;
            let exporter = c2u_assets::find_source2viewer().ok_or(c2u_assets::AssetError::ExporterNotFound)?;
            let cache = cache.unwrap_or_else(c2u_assets::default_cache_root);
            let t = Instant::now();
            let export = c2u_assets::export_map_with_normal_strength(
                &cs2, &exporter, &name, &cache, force, normal_strength,
            )?;
            if export.fresh {
                eprintln!("exported {name} in {:.1}s", t.elapsed().as_secs_f64());
            } else {
                eprintln!("{name} is up to date (cached)");
            }
            println!("{}", export.gltf.display());
        }
    }
    Ok(())
}

fn export_scene_weapons(scene: Option<&Path>, cache: Option<PathBuf>, force: bool, audio_only: bool) -> Result<()> {
    use c2u_assets::{WeaponRequest, WeaponSkin, default_weapon_cache_root, export_weapon_audio, export_weapons};

    let scene = scene.map(c2u_scene::read).transpose()?;
    let cs2 = c2u_assets::find_cs2()?;
    let viewer = c2u_assets::find_source2viewer().ok_or(c2u_assets::AssetError::ExporterNotFound)?;
    let cache = cache.unwrap_or_else(default_weapon_cache_root);
    let audio_names = scene.as_ref().map(|scene| {
        let mut names: BTreeSet<_> = scene.weapons.iter().cloned().collect();
        for event in scene.events.iter().filter(|event| event.name == "weapon_fire") {
            if let Some(c2u_scene::Value::Str(name)) = event.fields.get("weapon") {
                names.insert(name.clone());
            }
        }
        names.into_iter().collect::<Vec<_>>()
    });
    match export_weapon_audio(&cs2, &viewer, &cache, audio_names.as_deref(), force) {
        Ok(audio) => {
            eprintln!("gunshots: {} exported, {} cached, {} sample or event issues", audio.exported, audio.reused, audio.skipped.len());
            for skipped in audio.skipped {
                eprintln!("  {skipped}");
            }
            if audio_only {
                println!("{}", audio.manifest.display());
                return Ok(());
            }
        }
        Err(error) if audio_only => return Err(error.into()),
        Err(error) => eprintln!("original gunshots unavailable; UE will use its audio fallback: {error}"),
    }

    let mut unique = BTreeMap::new();
    if let Some(scene) = &scene {
        for name in &scene.weapons {
            unique.insert((name.clone(), 0, 0, 0), WeaponRequest { name: name.clone(), skin: None });
        }
        for player in &scene.players {
            for (tick, &weapon_index) in player.weapon.iter().enumerate() {
                let Some(name) = scene.weapons.get(weapon_index as usize) else { continue };
                let Some(paint_kit) = player.weapon_paint_kit.get(tick).copied().flatten().filter(|kit| *kit != 0) else { continue };
                let Some(wear) = player.weapon_wear.get(tick).copied().flatten() else { continue };
                let Some(seed) = player.weapon_paint_seed.get(tick).copied().flatten() else { continue };
                unique.entry((name.clone(), paint_kit, wear.to_bits(), seed)).or_insert_with(|| WeaponRequest {
                    name: name.clone(),
                    skin: Some(WeaponSkin { paint_kit, wear, seed }),
                });
            }
        }
    }
    let requests: Vec<_> = unique.into_values().collect();
    let report = export_weapons(&cs2, &viewer, &cache, &requests, force)?;
    let names: Vec<String> = if requests.is_empty() {
        let raw = std::fs::read(&report.manifest)?;
        let manifest: serde_json::Value = serde_json::from_slice(&raw)?;
        manifest["weapons"].as_object().into_iter().flat_map(|map| map.keys().cloned()).collect()
    } else {
        requests.into_iter().map(|request| request.name).collect()
    };
    let skipped_inspect = c2u_assets::export_weapon_inspects(&cs2, &viewer, &cache, &names, force)?;
    if !skipped_inspect.is_empty() {
        eprintln!("no original inspect clip: {}", skipped_inspect.join(", "));
    }
    eprintln!("weapons: {} exported, {} cached, {} skipped", report.exported, report.reused, report.skipped.len());
    for skipped in report.skipped {
        eprintln!("  {skipped}");
    }
    println!("{}", report.manifest.display());
    Ok(())
}

fn agent_export_environment(cache: Option<PathBuf>) -> Result<(c2u_assets::Cs2Install, PathBuf, PathBuf)> {
    let cs2 = c2u_assets::find_cs2()?;
    let viewer = c2u_assets::find_source2viewer().ok_or(c2u_assets::AssetError::ExporterNotFound)?;
    let cache = std::path::absolute(cache.unwrap_or_else(c2u_assets::default_agent_cache_root))?;
    Ok((cs2, viewer, cache))
}

fn map_agent_id(team: u8) -> Option<u32> {
    match team {
        2 => Some(5036),
        3 => Some(5037),
        _ => None,
    }
}

fn export_scene_agents(scene: &Path, output: &Path, cache: Option<PathBuf>, force: bool) -> Result<()> {
    if output.canonicalize().ok().zip(scene.canonicalize().ok()).is_some_and(|(out, src)| out == src) {
        anyhow::bail!("agent manifest path must differ from the scene path");
    }
    let scene = c2u_scene::read(scene)?;
    const MAP_DEFAULT_IDS: [u32; 2] = [5036, 5037];
    let ids: BTreeSet<_> = scene.players.iter().flat_map(|p| p.agent_def_index.iter().flatten().copied())
        .filter(|id| !matches!(id, 0 | 65535)).collect();
    let paths: BTreeSet<_> = scene.players.iter().flat_map(|p| p.agent_model_path.iter().flatten())
        .filter(|path| !path.is_empty()).map(|path| path.replace('\\', "/").to_ascii_lowercase()).collect();
    let default_ids: BTreeSet<_> = ids.iter().copied().filter(|id| MAP_DEFAULT_IDS.contains(id))
        .chain(scene.players.iter().flat_map(|p| p.team.iter().zip(&p.alive))
            .filter(|(_, alive)| **alive)
            .filter_map(|(&team, _)| map_agent_id(team)))
        .collect();
    let mut manifest = AgentManifest::default();
    if ids.is_empty() && paths.is_empty() && default_ids.is_empty() {
        manifest.write_to(output)?;
        return Ok(());
    }
    let (cs2, viewer, cache) = agent_export_environment(cache)?;
    let exporter = AgentExporter::new(&cs2, &viewer, &cache)?;
    let mut requested = BTreeMap::<AgentModel, (Vec<u32>, Vec<String>)>::new();
    let mut index = AgentManifest::default();
    let items = if ids.is_empty() && default_ids.is_empty() {
        BTreeMap::new()
    } else {
        exporter.items().unwrap_or_else(|err| {
            eprintln!("warning: could not read the local CS2 agent items table: {err}");
            BTreeMap::new()
        })
    };
    let map = scene.meta.map_name.to_ascii_lowercase();
    let map_defaults = if default_ids.is_empty() {
        BTreeMap::new()
    } else {
        exporter.map_default_models(&map).unwrap_or_else(|err| {
            eprintln!("warning: could not resolve map default agent models: {err}");
            BTreeMap::new()
        })
    };
    let phoenix = AgentModel::parse("characters/models/tm_phoenix/tm_phoenix.vmdl")?;
    for id in default_ids {
        let models = map_defaults.get(&id).map(Vec::as_slice).unwrap_or_default();
        let fallback = items.get(&id).filter(|model| !models.contains(model));
        let exported = (id == 5036).then_some((&phoenix, "Phoenix default")).into_iter()
            .chain(models.iter().filter(|model| id != 5036 || *model != &phoenix).map(|model| (model, "map default")))
            .chain(fallback.map(|model| (model, "items table default")))
            .find_map(|(model, source)| match exporter.export(model, force) {
                Ok((file, fresh)) => {
                    let relative = model.relative_gltf();
                    eprintln!("{} {source} {relative} for {map} ({id})", if fresh { "exported" } else { "cached" });
                    Some((file, relative))
                }
                Err(err) => {
                    eprintln!("warning: {err}");
                    None
                }
            });
        if let Some((file, relative)) = exported {
            manifest.by_id.insert(id, file.to_string_lossy().replace('\\', "/"));
            index.map_defaults.entry(map.clone()).or_default().insert(id, relative);
        } else {
            eprintln!("warning: no available default agent {id} for {map}");
        }
    }
    for id in ids.into_iter().filter(|id| !MAP_DEFAULT_IDS.contains(id)) {
        if let Some(model) = items.get(&id) {
            requested.entry(model.clone()).or_default().0.push(id);
        } else {
            eprintln!("warning: agent definition {id} has no model in the local CS2 items table");
        }
    }
    for path in paths {
        match AgentModel::parse(&path) {
            Ok(model) => requested.entry(model).or_default().1.push(path),
            Err(err) => eprintln!("warning: {err}"),
        }
    }
    for (model, (ids, paths)) in requested {
        match exporter.export(&model, force) {
            Ok((file, fresh)) => {
                let absolute = file.to_string_lossy().replace('\\', "/");
                let relative = model.relative_gltf();
                eprintln!("{} {relative}", if fresh { "exported" } else { "cached" });
                for id in ids {
                    manifest.by_id.insert(id, absolute.clone());
                    index.by_id.insert(id, relative.clone());
                }
                for path in paths {
                    manifest.by_path.insert(path.clone(), absolute.clone());
                    index.by_path.insert(path, relative.clone());
                }
            }
            Err(err) => eprintln!("warning: {err}"),
        }
    }
    let mut glove_requests = BTreeSet::new();
    for player in &scene.players {
        for (row, definition) in player.glove_def_index.iter().enumerate() {
            let Some(definition) = *definition else { continue };
            let Some(paint_kit) = player.glove_paint_kit.get(row).copied().flatten() else { continue };
            let Some(wear) = player.glove_wear.get(row).copied().flatten() else { continue };
            let base = player.agent_model_path.get(row).and_then(Option::as_deref)
                .and_then(|path| manifest.by_path.get(&path.replace('\\', "/").to_ascii_lowercase()))
                .or_else(|| player.agent_def_index.get(row).copied().flatten().and_then(|id| manifest.by_id.get(&id)))
                .or_else(|| player.team.get(row).copied().and_then(map_agent_id).and_then(|id| manifest.by_id.get(&id)));
            if let Some(base) = base {
                glove_requests.insert((base.clone(), definition, paint_kit, wear.to_bits()));
            }
        }
    }
    for (base, definition, paint_kit, wear_bits) in glove_requests {
        match c2u_assets::export_glove_variant(&cs2, &viewer, Path::new(&base), definition, paint_kit, f32::from_bits(wear_bits), force) {
            Ok((variant, fresh)) => {
                let key = format!("{}/{definition}/{paint_kit}/{wear_bits:08x}", base.to_ascii_lowercase());
                manifest.by_glove.insert(key, variant.to_string_lossy().replace('\\', "/"));
                eprintln!("{} gloves {definition}/{paint_kit}", if fresh { "exported" } else { "cached" });
            }
            Err(err) => eprintln!("warning: gloves {definition}/{paint_kit}: {err}"),
        }
    }
    exporter.merge_index(index)?;
    manifest.write_to(output)?;
    Ok(())
}

fn load(demo: &PathBuf) -> Result<Scene> {
    let t = Instant::now();
    let scene = c2u_demo::load_scene(demo).with_context(|| format!("parsing {}", demo.display()))?;
    eprintln!("parsed {} in {:.1}s", demo.display(), t.elapsed().as_secs_f64());
    Ok(scene)
}

fn print_info(s: &Scene) {
    let m = &s.meta;
    let secs = (m.last_tick - m.first_tick) as f32 / m.tick_rate;
    println!("map:      {}", m.map_name);
    if let Some(server) = &m.server_name {
        println!("server:   {server}");
    }
    println!(
        "ticks:    {}..{} ({}m{:02}s @ {} tick)",
        m.first_tick,
        m.last_tick,
        (secs / 60.0) as u32,
        (secs % 60.0) as u32,
        m.tick_rate
    );
    let rounds = s.events.iter().filter(|e| e.name == "round_end").count();
    println!("rounds:   {rounds}");
    println!("players:  {}", s.players.len());
    for p in &s.players {
        let team = match p.team.last() {
            Some(2) => "T ",
            Some(3) => "CT",
            _ => "--",
        };
        println!("  [{team}] {:<24} {:>17}  {} samples", p.name, p.steamid, p.len());
    }
    let mut counts: BTreeMap<&str, usize> = BTreeMap::new();
    for e in &s.events {
        *counts.entry(e.name.as_str()).or_default() += 1;
    }
    println!("events:   {}", s.events.len());
    for (name, n) in counts {
        println!("  {name:<26} {n}");
    }
    println!("weapons:  {}", s.weapons.join(", "));
}
