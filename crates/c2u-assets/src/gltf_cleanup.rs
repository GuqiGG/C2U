//! Post-processing of exported map glTFs.
//!
//! Some CS2 surfaces only look right with CS2's own shaders. Drawn with a generic
//! glTF material they become artefacts (e.g. `csgo_effects` dust cards render as
//! big white streaks), and C2U makes its own atmospheric effects anyway, so they
//! are removed from the export.

use serde_json::Value;
use std::collections::{HashMap, HashSet};
use std::path::Path;

/// CS2 shaders whose surfaces are dropped from map exports.
pub const SKIPPED_SHADERS: &[&str] = &[
    // Soft particle-like cards: floating dust, light beams, smoke sheets.
    "csgo_effects.vfx",
];

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct CleanupStats {
    pub primitives_removed: usize,
    pub meshes_removed: usize,
}

/// Removes every primitive whose material uses one of [`SKIPPED_SHADERS`] (read
/// from the `extras.vmat.ShaderName` Source2Viewer writes), drops meshes left
/// empty, and re-indexes node references. Rewrites the file in place.
pub fn remove_skipped_surfaces(gltf_path: &Path) -> std::io::Result<CleanupStats> {
    let text = std::fs::read_to_string(gltf_path)?;
    let mut doc: Value = serde_json::from_str(&text).map_err(std::io::Error::other)?;
    let stats = clean(&mut doc);
    if stats != CleanupStats::default() {
        std::fs::write(gltf_path, serde_json::to_vec(&doc).map_err(std::io::Error::other)?)?;
    }
    Ok(stats)
}

pub(crate) fn prepare_map(
    gltf_path: &Path,
    normal_strength: f32,
    breakables_path: &Path,
    vents: &str,
) -> std::io::Result<String> {
    let mut doc: Value = serde_json::from_slice(&std::fs::read(gltf_path)?)
        .map_err(std::io::Error::other)?;
    clean(&mut doc);
    let breakables = crate::breakables::collect(&doc, vents);
    std::fs::write(
        breakables_path,
        serde_json::to_vec_pretty(&breakables).map_err(std::io::Error::other)?,
    )?;
    apply_emissive_strength(&mut doc, EMISSIVE_NITS);
    let dir = gltf_path.parent().unwrap();
    // Integrate the exported normals before synthesized ones replace defaults.
    let height_report = crate::height_maps::generate(&mut doc, dir, normal_strength)?;
    crate::normal_maps::generate(&mut doc, dir, normal_strength)?;
    std::fs::write(gltf_path, serde_json::to_vec(&doc).map_err(std::io::Error::other)?)?;
    Ok(height_report)
}

fn clean(doc: &mut Value) -> CleanupStats {
    let skipped_materials: HashSet<u64> = doc["materials"]
        .as_array()
        .map(|mats| {
            mats.iter()
                .enumerate()
                .filter(|(_, m)| {
                    m.pointer("/extras/vmat/ShaderName")
                        .and_then(Value::as_str)
                        .is_some_and(|s| SKIPPED_SHADERS.contains(&s))
                })
                .map(|(i, _)| i as u64)
                .collect()
        })
        .unwrap_or_default();
    if skipped_materials.is_empty() {
        return CleanupStats::default();
    }

    let mut stats = CleanupStats::default();
    let Some(meshes) = doc.get_mut("meshes").and_then(Value::as_array_mut) else {
        return stats;
    };

    // Drop the primitives, then the meshes left with none (glTF requires at least one).
    let mut remap: HashMap<u64, u64> = HashMap::new();
    let mut kept = Vec::with_capacity(meshes.len());
    for (old_index, mut mesh) in std::mem::take(meshes).into_iter().enumerate() {
        if let Some(prims) = mesh.get_mut("primitives").and_then(Value::as_array_mut) {
            let before = prims.len();
            prims.retain(|p| !p["material"].as_u64().is_some_and(|m| skipped_materials.contains(&m)));
            stats.primitives_removed += before - prims.len();
            if prims.is_empty() {
                stats.meshes_removed += 1;
                continue;
            }
        }
        remap.insert(old_index as u64, kept.len() as u64);
        kept.push(mesh);
    }
    *meshes = kept;

    if let Some(nodes) = doc.get_mut("nodes").and_then(Value::as_array_mut) {
        for node in nodes.iter_mut().filter_map(Value::as_object_mut) {
            let Some(old) = node.get("mesh").and_then(Value::as_u64) else { continue };
            match remap.get(&old) {
                Some(&new) => {
                    node.insert("mesh".into(), Value::from(new));
                }
                None => {
                    node.remove("mesh");
                    node.remove("skin");
                    node.remove("weights");
                }
            }
        }
    }
    stats
}

/// Luminance (cd/m², i.e. UE emissive units with physical exposure) given to the map's
/// self-illuminated surfaces: frosted bulbs and lit signs are thousands of nits. At 1.0,
/// what the exporter writes, they are invisible under daylight-range exposure.
pub const EMISSIVE_NITS: f64 = 5000.0;

/// Gives every material with an emissive colour a physical brightness via
/// `KHR_materials_emissive_strength` (read by glTFRuntime). Rewrites the file in place.
pub fn set_emissive_strength(gltf_path: &Path) -> std::io::Result<usize> {
    let text = std::fs::read_to_string(gltf_path)?;
    let mut doc: Value = serde_json::from_str(&text).map_err(std::io::Error::other)?;
    let count = apply_emissive_strength(&mut doc, EMISSIVE_NITS);
    if count > 0 {
        std::fs::write(gltf_path, serde_json::to_vec(&doc).map_err(std::io::Error::other)?)?;
    }
    Ok(count)
}

fn apply_emissive_strength(doc: &mut Value, nits: f64) -> usize {
    let mut count = 0;
    if let Some(mats) = doc.get_mut("materials").and_then(Value::as_array_mut) {
        for m in mats.iter_mut().filter_map(Value::as_object_mut) {
            let emissive = m.get("emissiveFactor").and_then(Value::as_array).is_some_and(|f| {
                f.iter().any(|c| c.as_f64().is_some_and(|c| c > 0.0))
            }) || m.contains_key("emissiveTexture");
            if !emissive {
                continue;
            }
            let ext = m.entry("extensions").or_insert_with(|| Value::Object(Default::default()));
            if let Some(ext) = ext.as_object_mut() {
                ext.insert("KHR_materials_emissive_strength".into(), serde_json::json!({"emissiveStrength": nits}));
                count += 1;
            }
        }
    }
    if count > 0 {
        let used = doc
            .as_object_mut()
            .map(|d| d.entry("extensionsUsed").or_insert_with(|| Value::Array(vec![])));
        if let Some(Value::Array(used)) = used {
            if !used.iter().any(|v| v == "KHR_materials_emissive_strength") {
                used.push("KHR_materials_emissive_strength".into());
            }
        }
    }
    count
}

#[cfg(test)]
mod tests {
    #[test]
    fn emissive_materials_get_a_physical_strength() {
        let mut doc = json!({
            "materials": [
                {"emissiveFactor": [1, 1, 1]},
                {"emissiveFactor": [0, 0, 0]},
                {"name": "plain"}
            ]
        });
        assert_eq!(apply_emissive_strength(&mut doc, 5000.0), 1);
        assert_eq!(doc["materials"][0]["extensions"]["KHR_materials_emissive_strength"]["emissiveStrength"], 5000.0);
        assert!(doc["materials"][1].get("extensions").is_none());
        assert_eq!(doc["extensionsUsed"], json!(["KHR_materials_emissive_strength"]));
    }

    use super::*;
    use serde_json::json;

    #[test]
    fn removes_effect_primitives_and_reindexes_meshes() {
        let mut doc = json!({
            "materials": [
                {"extras": {"vmat": {"ShaderName": "csgo_lightmappedgeneric.vfx"}}},
                {"extras": {"vmat": {"ShaderName": "csgo_effects.vfx"}}},
                {"name": "no extras"}
            ],
            "meshes": [
                {"name": "dust only", "primitives": [{"material": 1}]},
                {"name": "mixed", "primitives": [{"material": 0}, {"material": 1}, {"material": 2}]},
                {"name": "wall", "primitives": [{"material": 0}]}
            ],
            "nodes": [
                {"name": "a", "mesh": 0, "skin": 0},
                {"name": "b", "mesh": 1},
                {"name": "c", "mesh": 2},
                {"name": "d"}
            ]
        });
        let stats = clean(&mut doc);
        assert_eq!(stats, CleanupStats { primitives_removed: 2, meshes_removed: 1 });
        assert_eq!(doc["meshes"].as_array().unwrap().len(), 2);
        assert_eq!(doc["meshes"][0]["name"], "mixed");
        assert_eq!(doc["meshes"][0]["primitives"], json!([{"material": 0}, {"material": 2}]));
        assert!(doc["nodes"][0].get("mesh").is_none() && doc["nodes"][0].get("skin").is_none());
        assert_eq!(doc["nodes"][1]["mesh"], 0);
        assert_eq!(doc["nodes"][2]["mesh"], 1);
        assert!(doc["nodes"][3].get("mesh").is_none());
    }

    #[test]
    fn leaves_clean_exports_alone() {
        let mut doc = json!({
            "materials": [{"extras": {"vmat": {"ShaderName": "csgo_vertexlitgeneric.vfx"}}}],
            "meshes": [{"primitives": [{"material": 0}]}],
            "nodes": [{"mesh": 0}]
        });
        let before = doc.clone();
        assert_eq!(clean(&mut doc), CleanupStats::default());
        assert_eq!(doc, before);
    }
}
