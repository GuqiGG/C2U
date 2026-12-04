use super::*;
use demoparser::first_pass::parser_settings::FirstPassParser;
use demoparser::parse_demo::frame_bytes;
use std::collections::BTreeSet;

// C2U_DEMO_PROBE=out/test_demo.dem cargo test -p c2u-demo probe_breakable_events -- --ignored --nocapture
#[test]
#[ignore = "requires a local CS2 demo"]
fn probe_breakable_events() {
    let path = std::env::var_os("C2U_DEMO_PROBE").expect("set C2U_DEMO_PROBE to a local .dem path");
    let bytes = std::fs::read(path).unwrap();
    let huf = create_huffman_lookup_table();
    let mut inputs = parser_inputs(&Vec::new(), vec!["all".into()], &huf).unwrap();
    inputs.list_props = true;
    let mut first = FirstPassParser::new(&inputs);
    let meta = first.parse_demo(frame_bytes(&bytes), false).unwrap();
    let mut descriptors: Vec<_> = meta.ge_list.iter().collect();
    descriptors.sort_by_key(|(id, _)| **id);
    println!("header: {:?}", meta.header);
    println!("breakable legacy event descriptors:");
    for (id, desc) in descriptors {
        if desc.name().contains("break") {
            let keys: Vec<_> = desc
                .keys
                .iter()
                .map(|key| (key.name(), key.r#type()))
                .collect();
            println!("  {} {id} {keys:?}", desc.name());
        }
    }
    let classes: BTreeSet<_> = meta
        .cls_by_id
        .iter()
        .map(|class| class.name.as_str())
        .filter(|name| {
            let name = name.to_ascii_lowercase();
            name.contains("breakable")
                || name.contains("dynamicprop")
                || name.contains("physicsprop")
        })
        .collect();
    println!("network classes: {classes:?}");
    let output = Parser::new(inputs, ParsingMode::ForceSingleThreaded)
        .parse_demo(&bytes)
        .unwrap();
    let mut counts = BTreeMap::new();
    for ev in &output.game_events {
        *counts.entry(ev.name.as_str()).or_insert(0) += 1;
        if ev.name.contains("break") {
            println!("  {ev:?}");
        }
    }
    for name in &output.game_events_counter {
        counts.entry(name.as_str()).or_insert(0);
    }
    println!("observed event counts: {counts:?}");
    let props: BTreeSet<_> = output
        .uniq_prop_names
        .iter()
        .filter(|name| {
            let name = name.to_ascii_lowercase();
            name.contains("breakable")
                || name.contains("dynamicprop")
                || name.contains("physicsprop")
        })
        .collect();
    println!("updated breakable/prop fields: {props:?}");
}

// Uses the audited local fixture. Tick values are expectations for this demo only.
#[test]
#[ignore = "requires the locally audited out/test_demo.dem"]
fn restores_audited_market_shutter_breaks() {
    let path = std::env::var_os("C2U_DEMO_PROBE").expect("set C2U_DEMO_PROBE to the audited demo");
    let scene = load_scene(Path::new(&path)).unwrap();
    scene.validate().unwrap();
    assert_eq!(scene.meta.map_name, "de_mirage");
    let expected_ticks = [2384, 11632, 17419, 24738, 28253, 33392, 41028, 49264, 54077];
    let positions = [-4874.26, 685.4825, -182.88];
    let evidence = Value::Str("entity_removed".into());
    let breaks: Vec<_> = scene
        .events
        .iter()
        .filter(|event| event.name == "break_prop" && !event.fields.contains_key("model"))
        .collect();
    let ticks: Vec<_> = breaks.iter().map(|event| event.tick).collect();
    assert_eq!(ticks, expected_ticks);
    let round_starts: BTreeSet<_> = scene
        .events
        .iter()
        .filter(|event| event.name == "round_start")
        .map(|event| event.tick)
        .collect();
    let mut break_rounds = BTreeSet::new();
    for event in breaks {
        assert_eq!(event.fields.get("evidence"), Some(&evidence));
        let Some(Value::Vec3(position)) = event.fields.get("position") else {
            panic!("break at {} is missing its origin", event.tick);
        };
        for (actual, expected) in position.iter().zip(positions) {
            assert!((actual - expected).abs() < 0.01, "{position:?}");
        }
        let round_start = round_starts
            .range(..event.tick)
            .next_back()
            .copied()
            .unwrap_or(scene.meta.first_tick);
        assert!(
            break_rounds.insert(round_start),
            "multiple shutter breaks in the same round"
        );
        println!(
            "tick {} (round starts at {round_start}): {position:?}",
            event.tick
        );
    }
}

#[test]
#[ignore = "requires the locally audited out/test_demo.dem"]
fn restores_audited_mirage_covers() {
    let path = std::env::var_os("C2U_DEMO_PROBE").expect("set C2U_DEMO_PROBE to the audited demo");
    let scene = load_scene(Path::new(&path)).unwrap();
    scene.validate().unwrap();
    let mut ticks = BTreeMap::<&str, Vec<i32>>::new();
    for event in scene
        .events
        .iter()
        .filter(|event| event.name == "break_prop")
    {
        if let Some(Value::Str(model)) = event.fields.get("model") {
            ticks.entry(model).or_default().push(event.tick);
        }
    }
    assert_eq!(
        ticks,
        BTreeMap::from([
            (
                "models/props/de_mirage/wall_hole_cover_sheetmetal.vmdl",
                vec![1996, 10970, 17114, 23362, 28044, 33112, 40828, 47803, 53824]
            ),
            (
                "models/props/de_mirage/wall_hole_b_cover_sheetmetal.vmdl",
                vec![4408, 19381, 25812, 34039, 41867, 51718]
            ),
        ])
    );
}
