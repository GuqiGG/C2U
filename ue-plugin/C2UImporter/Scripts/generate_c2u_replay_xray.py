"""Build the replay X-ray postprocess material with UE 5.8 Python.

With PythonScriptPlugin enabled, run this file in the editor or use
UnrealEditor-Cmd -run=pythonscript -script=<absolute path>.
"""

import unreal


ASSET_DIRECTORY = "/Game/C2U/Materials"
ASSET_NAME = "M_C2U_ReplayXRay"
EDIT = unreal.MaterialEditingLibrary


# Palette values are in display space because the pass runs after tonemapping.
# Stencil IDs match AC2UPlayerProxy::UpdateReplayXRayStencil.
COMPOSITE = """
const float3 Scene = SceneColor.rgb;
const float Team = Stencil.r;
if ((Team != 2.0 && Team != 3.0) || FirstPerson.r > 0.5)
{
    return Scene;
}

// The textures store linear depth in centimeters. Ignore small disagreements
// between the main and custom depth passes at visible surfaces.
const float Occlusion = smoothstep(2.0, 8.0, PlayerDepth.r - SceneDepth.r);
if (Occlusion <= 0.0)
{
    return Scene;
}

const float2 UV = GetDefaultSceneTextureUV(Parameters, PPI_CustomStencil);
const float2 Texel = GetSceneTextureBufferSize(PPI_CustomStencil).zw;
const float2 Directions[4] = {
    float2(-1.0, 0.0), float2(1.0, 0.0), float2(0.0, -1.0), float2(0.0, 1.0)
};
float Edge = 0.0;
[unroll]
for (int Index = 0; Index < 4; ++Index)
{
    const float2 NeighborUV = ClampSceneTextureUV(UV + Directions[Index] * Texel, PPI_CustomStencil);
    const float NeighborTeam = SceneTextureLookup(NeighborUV, PPI_CustomStencil, false).r;
    Edge = max(Edge, step(0.5, abs(Team - NeighborTeam)));
}

const float3 Color = Team == 2.0 ? float3(1.0, 0.84, 0.06) : float3(0.13, 0.56, 1.0);
return lerp(Scene, Color, Occlusion * lerp(0.28, 0.92, Edge));
"""


def generate():
    path = f"{ASSET_DIRECTORY}/{ASSET_NAME}"
    if unreal.EditorAssetLibrary.does_asset_exist(path):
        material = unreal.load_asset(path)
    else:
        material = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
            ASSET_NAME, ASSET_DIRECTORY, unreal.Material, unreal.MaterialFactoryNew()
        )
    if not isinstance(material, unreal.Material):
        raise RuntimeError(f"Expected a Material at {path}")

    EDIT.delete_all_material_expressions(material)
    material.set_editor_properties({
        "material_domain": unreal.MaterialDomain.MD_POST_PROCESS,
        "blendable_location": unreal.BlendableLocation.BL_SCENE_COLOR_AFTER_TONEMAPPING,
    })

    texture_id = unreal.SceneTextureId
    sources = {
        "SceneColor": texture_id.PPI_POST_PROCESS_INPUT0,
        "Stencil": texture_id.PPI_CUSTOM_STENCIL,
        "PlayerDepth": texture_id.PPI_CUSTOM_DEPTH,
        "SceneDepth": texture_id.PPI_SCENE_DEPTH,
        "FirstPerson": texture_id.PPI_IS_FIRST_PERSON,
    }
    pins = []
    for name in sources:
        pin = unreal.CustomInput()
        pin.set_editor_property("input_name", name)
        pins.append(pin)
    composite = EDIT.create_material_expression(material, unreal.MaterialExpressionCustom)
    composite.set_editor_properties({
        "description": "Replay X-ray composite",
        "code": COMPOSITE,
        "output_type": unreal.CustomMaterialOutputType.CMOT_FLOAT3,
        "inputs": pins,
    })
    for name, scene_texture_id in sources.items():
        sample = EDIT.create_material_expression(material, unreal.MaterialExpressionSceneTexture)
        sample.set_editor_property("scene_texture_id", scene_texture_id)
        if not EDIT.connect_material_expressions(sample, "Color", composite, name):
            raise RuntimeError(f"Could not connect {name} on {path}")
    if not EDIT.connect_material_property(composite, "", unreal.MaterialProperty.MP_EMISSIVE_COLOR):
        raise RuntimeError(f"Could not connect Emissive Color on {path}")

    EDIT.layout_material_expressions(material)
    errors = list(EDIT.recompile_material(material))
    if errors:
        raise RuntimeError(f"Could not compile {path}: {errors}")
    if not unreal.EditorAssetLibrary.save_loaded_asset(material, only_if_is_dirty=False):
        raise RuntimeError(f"Could not save {path}")
    unreal.log(f"C2U material saved: {material.get_path_name()}")


if __name__ == "__main__":
    generate()
