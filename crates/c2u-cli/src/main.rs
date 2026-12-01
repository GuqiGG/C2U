use anyhow::{Context, Result};
use c2u_scene::Scene;
use clap::{Parser, Subcommand};
use std::collections::BTreeMap;
use std::path::PathBuf;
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
    }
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
