use super::*;
use demoparser::first_pass::parser_settings::FirstPassParser;
use demoparser::parse_demo::frame_bytes;
use std::collections::BTreeSet;

// Run with C2U_DEMO_PROBE set to a local .dem path.
#[test]
#[ignore = "requires a local CS2 demo"]
fn probe_equipment_fields() {
    let path = std::env::var_os("C2U_DEMO_PROBE").expect("set C2U_DEMO_PROBE to a local .dem path");
    let path = Path::new(&path);
    let bytes = std::fs::read(path).unwrap();
    if let Some(output) = std::env::var_os("C2U_DEMO_PROBE_SCENE") {
        c2u_scene::write(&load_scene(path).unwrap(), Path::new(&output)).unwrap();
    }
    let props = [
        AGENT_DEF_PROP,
        "agent_skin",
        PAWN_MODEL_PROP,
        "CCSPlayerPawn.m_nModelIndex",
        "m_hModel",
        "item_def_idx",
        "weapon_skin_id",
        "weapon_paint_seed",
        "weapon_float",
        "weapon_stickers",
        "fall_back_paint_kit",
        "fall_back_seed",
        "fall_back_wear",
        "fall_back_stat_track",
        "glove_item_idx",
        "glove_paint_id",
        "glove_paint_seed",
        "glove_paint_float",
    ];
    let wanted = props.iter().map(|s| s.to_string()).collect();
    let huf = create_huffman_lookup_table();
    let inputs = parser_inputs(&wanted, vec![], &huf).unwrap();
    let mut first_pass = FirstPassParser::new(&inputs);
    let metadata = first_pass.parse_demo(frame_bytes(&bytes), false).unwrap();
    println!("Map: {:?}", metadata.header.get("map_name"));
    println!("Demo addons: {:?}", metadata.header.get("addons"));
    // Pinned parser exposes table metadata only as Debug; inspect its names for diagnostics.
    let names: Vec<_> = metadata.string_tables.iter().map(|table| {
        let debug = format!("{table:?}");
        debug.split('"').nth(1).unwrap_or("?").to_owned()
    }).collect();
    println!("String tables: {names:?}");
    let mut inputs = inputs;
    inputs.list_props = true;
    let out = Parser::new(inputs, ParsingMode::Normal).parse_demo(&bytes).unwrap();
    let mut candidates: Vec<_> = out.uniq_prop_names.iter().filter(|name| {
        name.starts_with("CCSPlayerPawn") && (name.contains("Model") || name.contains("Glove"))
    }).collect();
    candidates.sort();
    println!("Applied pawn model/glove properties: {candidates:?}");
    let cols = Columns::new(&out);
    for prop in props {
        let Some(values) = cols.get(prop) else {
            println!("{prop}: absent or all nil");
            continue;
        };
        let mut sample = BTreeSet::new();
        macro_rules! push_values {
            ($rows:expr) => {{
                let mut count = 0;
                for value in $rows.iter().flatten() {
                    if sample.len() < 12 { sample.insert(format!("{value:?}")); }
                    count += 1;
                }
                (count, $rows.len())
            }};
        }
        let (present, total) = match values {
            VarVec::U32(rows) => push_values!(rows),
            VarVec::I32(rows) => push_values!(rows),
            VarVec::U64(rows) => push_values!(rows),
            VarVec::F32(rows) => push_values!(rows),
            VarVec::String(rows) => push_values!(rows),
            VarVec::StrDict(dict) => {
                sample.extend(dict.values.iter().take(12).cloned());
                (dict.iter().flatten().count(), dict.codes.len())
            }
            VarVec::Stickers(rows) => {
                for row in rows.iter().filter(|row| !row.is_empty()).take(12) {
                    sample.insert(format!("{row:?}"));
                }
                (rows.iter().filter(|row| !row.is_empty()).count(), rows.len())
            }
            _ => { println!("{prop}: unhandled column variant"); continue; }
        };
        println!("{prop}: {present}/{total}, samples {sample:?}");
    }
}
