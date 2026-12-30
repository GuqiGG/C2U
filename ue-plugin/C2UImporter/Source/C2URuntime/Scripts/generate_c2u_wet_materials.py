"""Build runtime wet-surface materials with the UE 5.8 editor Python plugin.

Run on the C2URenderer project via UnrealEditor-Cmd with glTFRuntime and the
PythonScriptPlugin enabled, using -run=pythonscript -script=<absolute path>.
The generator uses the existing C2U POM script, glTFRuntime functions/textures
and Unreal's ParallaxOcclusionMapping function. It updates the wet masters,
their two-sided instances and the shared MPC in /Game/C2U/Materials, which the
project cooks. Set C2U_ONLY=ground to rebuild the ground/wall reflection assets
without rebuilding the rain, flood and glove assets.
"""

from pathlib import Path
import runpy

import unreal

# Load the existing POM generator without running its main or writing bytecode.
POM = runpy.run_path(str(Path(__file__).resolve().parents[3] / "Scripts" / "generate_c2u_materials.py"))
Graph = POM["Graph"]
EDIT = POM["EDIT"]
PROP = POM["PROP"]
SAMPLER = POM["SAMPLER"]
load = POM["load"]
get_or_create = POM["get_or_create"]
save = POM["save"]

WETNESS = POM["WETNESS"]
OPAQUE = unreal.BlendMode.BLEND_OPAQUE


def standard_master(name, *, skeletal=False):
    material = get_or_create(name, unreal.Material, unreal.MaterialFactoryNew)
    EDIT.delete_all_material_expressions(material)
    material.set_editor_properties({
        "blend_mode": OPAQUE,
        "shading_model": unreal.MaterialShadingModel.MSM_DEFAULT_LIT,
        "two_sided": False,
        "use_material_attributes": False,
        "tangent_space_normal": True,
        "used_with_skeletal_mesh": skeletal,
    })
    graph = Graph(material)
    # The importer's own functions provide its dry PBR response and take the
    # same factor, texture, vertex color and UV parameters as the stock master.
    pbr = graph.function(load("/glTFRuntime/MF_GetPBR"))
    outputs = EDIT.get_material_expression_output_names(pbr[0])
    roughness = "Roughness" if "Roughness" in outputs else "Rougness"
    for output, prop in (
        ("BaseColor", PROP.MP_BASE_COLOR), (roughness, PROP.MP_ROUGHNESS),
        ("Metallic", PROP.MP_METALLIC), ("Specular", PROP.MP_SPECULAR),
        ("Normal", PROP.MP_NORMAL), ("Occlusion", PROP.MP_AMBIENT_OCCLUSION),
        ("Emissive", PROP.MP_EMISSIVE_COLOR),
    ):
        graph.connect((pbr[0], output), prop)
    return material


def add_cloth_sheen(material):
    """CS2 gloves use csgo_customglove with F_CLOTH_SHADING and g_flSheenScale 2: the fabric
    catches a bright, base-colored sheen at grazing angles, which is what makes bright
    patterns such as Sport Gloves | Hedge Maze read as glowing. Their detail normals are
    also strong (contrast 1.5), so seams and pattern grooves look deep."""
    graph = Graph(material)
    material.set_editor_property("shading_model", unreal.MaterialShadingModel.MSM_CLOTH)
    color = EDIT.get_material_property_input_node(material, PROP.MP_BASE_COLOR)
    color_out = EDIT.get_material_property_input_node_output_name(material, PROP.MP_BASE_COLOR)
    # Fuzz color: the base color lifted toward a brighter, more saturated sheen.
    fuzz = graph.custom(
        "C2U Glove Sheen", "float3 c = saturate(Color); return saturate(c * 1.9 + 0.04);",
        unreal.CustomMaterialOutputType.CMOT_FLOAT3, Color=(color, color_out),
    )
    graph.connect(fuzz, PROP.MP_SUBSURFACE_COLOR)
    # The Cloth amount (CustomData0) is not exposed to Python; unconnected it defaults to 1,
    # the full sheen CS2 uses for these gloves.
    normal = EDIT.get_material_property_input_node(material, PROP.MP_NORMAL)
    normal_out = EDIT.get_material_property_input_node_output_name(material, PROP.MP_NORMAL)
    deep = graph.custom(
        "C2U Glove Deep Normal", "float3 n = N; n.xy *= 1.6; return normalize(n);",
        unreal.CustomMaterialOutputType.CMOT_FLOAT3, N=(normal, normal_out),
    )
    graph.connect(deep, PROP.MP_NORMAL)
    return material


def add_wet_layer(material, collection, *, ground):
    graph = Graph(material)
    wetness = graph.node("CollectionParameter", collection=collection, parameter_name=WETNESS)
    color_prop = PROP.MP_BASE_COLOR
    roughness_prop = PROP.MP_ROUGHNESS
    normal_prop = PROP.MP_NORMAL
    specular_prop = PROP.MP_SPECULAR

    def dry(prop):
        node = EDIT.get_material_property_input_node(material, prop)
        if node is None:
            raise RuntimeError(f"Missing dry input {prop} on {material.get_path_name()}")
        return node, EDIT.get_material_property_input_node_output_name(material, prop)

    def blend(a, b, weight):
        return graph.math("LinearInterpolate", A=a, B=b, Alpha=weight)

    if ground:
        geometry_normal = graph.node("VertexNormalWS")
        position = graph.node("WorldPosition")
        # Use geometry normals to mask walls and risers. This mask is independent
        # of the material's normal input, so it can safely flatten that input.
        mask = graph.custom(
            "C2U Ground Wetness", "return saturate(Wetness) * smoothstep(0.68, 0.92, GeomNormal.z);",
            unreal.CustomMaterialOutputType.CMOT_FLOAT1,
            Wetness=graph.math("Max", A=wetness, B=graph.node("CollectionParameter", collection=collection,
                parameter_name=POM["WAXY_WET_REFLECTIONS"])), GeomNormal=geometry_normal,
        )
        # The continuous film spans neighboring slots. World-space pockets around
        # 1–3 m across sharpen the reflections without gating the film itself.
        puddle = graph.custom(
            "C2U Reflection Pockets", """
if (Film <= 0.0) return 0.0;
float2 p = Position.xy * 0.012;
float uneven = 0.50 + 0.23 * sin(p.x + 0.67 * p.y)
    + 0.18 * sin(-1.21 * p.x + 0.83 * p.y)
    + 0.08 * sin(2.9 * p.x + 2.3 * p.y);
return smoothstep(0.55, 0.82, uneven);
""",
            unreal.CustomMaterialOutputType.CMOT_FLOAT1,
            Film=mask, Position=position,
        )
        tint = blend(graph.constant(0.62), graph.constant(0.47), puddle)
        target_roughness = blend(graph.constant(0.16), graph.constant(0.05), puddle)
        film_normal_weight = blend(graph.constant(0.66), graph.constant(0.96), puddle)
        normal_weight = graph.math("Multiply", A=mask, B=film_normal_weight)
        target_specular = 0.54
    else:
        # The world subsystem writes only 0 or 1 to the shared collection.
        mask = wetness
        tint = graph.constant(0.76)
        target_roughness = graph.constant(0.29)
        normal_weight = graph.math("Multiply", A=mask, B=graph.constant(0.16))
        target_specular = 0.56

    dry_color = dry(color_prop)
    wet_color = graph.math("Multiply", A=dry_color, B=tint)
    surface_color = blend(dry_color, wet_color, mask)

    dry_roughness = dry(roughness_prop)
    if not ground:
        # Retain variation across leather, knuckles and fabric at full wetness.
        target_roughness = blend(dry_roughness, target_roughness, graph.constant(0.66))
    wet_roughness = graph.math("Min", A=dry_roughness, B=target_roughness)
    surface_roughness = blend(dry_roughness, wet_roughness, mask)

    flat_normal = graph.node("Constant3Vector", constant=unreal.LinearColor(0, 0, 1, 1))
    dry_normal = dry(normal_prop)
    surface_normal = blend(dry_normal, flat_normal, normal_weight)
    dry_specular = dry(specular_prop)
    boosted_specular = graph.math("Max", A=dry_specular, B=graph.constant(target_specular))
    surface_specular = blend(dry_specular, boosted_specular, mask)

    if ground:
        surface_color, surface_roughness, surface_normal, surface_specular, surface_metallic = POM["waxy_wet_reflections"](
            graph, collection, (surface_color, surface_roughness, surface_normal, surface_specular, dry(PROP.MP_METALLIC)),
            dry_color=dry_color, dry_roughness=dry_roughness, dry_normal=dry_normal,
        )
        graph.connect(surface_metallic, PROP.MP_METALLIC)

    graph.connect(surface_color, color_prop)
    graph.connect(surface_roughness, roughness_prop)
    graph.connect(surface_normal, normal_prop)
    graph.connect(surface_specular, specular_prop)

    save_surface_master(material)


def save_surface_master(material):
    POM["compile_material"](material)
    save(material)
    save(POM["build_two_sided"](material))


def flood_water_master(defaults):
    """Storm flood water on the engine's Single Layer Water shading model (the shading the UE
    Water plugin uses: physically based absorption, scattering, refraction, Lumen reflections).
    Normals: two layers of the Water plugin's own tiling wave normal (different scale, speed and
    direction, so nothing visibly repeats) plus the live ripple simulation (C2UWaterRipples:
    rain rings and wakes), which covers a window around the camera and fades at its border."""
    material = get_or_create("M_C2U_FloodWater", unreal.Material, unreal.MaterialFactoryNew)
    EDIT.delete_all_material_expressions(material)
    material.set_editor_properties({
        "blend_mode": unreal.BlendMode.BLEND_OPAQUE,
        "shading_model": unreal.MaterialShadingModel.MSM_SINGLE_LAYER_WATER,
        "two_sided": False,
        "use_material_attributes": False,
        "tangent_space_normal": True,
    })
    graph = Graph(material)
    flat_normal = defaults[2]
    waves = unreal.load_asset("/Water/Textures/Normals/T_Water_TilingNormal_Waves_02")
    world = graph.node("WorldPosition")
    time = graph.node("Time")
    window = graph.vector("RippleWindow", (0, 0, 0.0001, 0))  # x, y origin (cm), z = 1 / size
    uv_a = graph.custom("C2U Wave UV A", "return Position.xy / 420.0 + float2(0.021, 0.013) * Time;",
                        unreal.CustomMaterialOutputType.CMOT_FLOAT2, Position=world, Time=time)
    uv_b = graph.custom("C2U Wave UV B", """
float2 p = Position.xy / 190.0;
float2 r = float2(p.x * 0.8 - p.y * 0.6, p.x * 0.6 + p.y * 0.8);
return r + float2(-0.017, 0.029) * Time;""", unreal.CustomMaterialOutputType.CMOT_FLOAT2, Position=world, Time=time)
    ripple_uv = graph.custom("C2U Ripple UV", "return (Position.xy - Window.xy) * Window.z;",
                             unreal.CustomMaterialOutputType.CMOT_FLOAT2, Position=world, Window=window)
    wave_a = graph.sample("WaveNormal", waves, SAMPLER.SAMPLERTYPE_NORMAL, uv_a)
    wave_b = graph.sample("WaveNormalB", waves, SAMPLER.SAMPLERTYPE_NORMAL, uv_b)
    ripple = graph.sample("RippleNormal", flat_normal, SAMPLER.SAMPLERTYPE_NORMAL, ripple_uv)
    normal = graph.custom("C2U Flood Normal", """
float2 e = min(UV, 1.0 - UV);
float inside = saturate(min(e.x, e.y) * 12.0);
float3 a = normalize(float3(A.xy * WaveStrength, A.z));
float3 b = normalize(float3(B.xy * WaveStrength * 0.7, B.z));
float3 r = normalize(float3(Ripple.xy * inside, Ripple.z));
// Reoriented normal blends: waves, then the simulated ripples on top.
float3 t = a + float3(0, 0, 1); float3 u = b * float3(-1, -1, 1);
float3 w = normalize(t * dot(t, u) / t.z - u);
t = w + float3(0, 0, 1); u = r * float3(-1, -1, 1);
return normalize(t * dot(t, u) / t.z - u);
""", unreal.CustomMaterialOutputType.CMOT_FLOAT3,
        A=wave_a, B=wave_b, Ripple=ripple, UV=ripple_uv, WaveStrength=graph.scalar("WaveStrength", 0.22))
    graph.connect(graph.vector("WaterColor", (0.02, 0.02, 0.018, 1)), PROP.MP_BASE_COLOR)
    graph.connect(graph.scalar("Roughness", 0.02), PROP.MP_ROUGHNESS)
    graph.connect(graph.constant(0.0), PROP.MP_METALLIC)
    graph.connect(graph.constant(0.5), PROP.MP_SPECULAR)
    graph.connect(normal, PROP.MP_NORMAL)
    # Single Layer Water output: muddy run-off scatters and absorbs strongly (per metre).
    slw = graph.node("SingleLayerWaterMaterialOutput")
    graph.link(graph.vector("Scattering", (0.22, 0.17, 0.11, 1)), slw, "ScatteringCoefficients")
    graph.link(graph.vector("Absorption", (0.55, 0.62, 0.75, 1)), slw, "AbsorptionCoefficients")
    graph.link(graph.constant(0.1), slw, "PhaseG")
    EDIT.layout_material_expressions(material)
    errors = list(EDIT.recompile_material(material))
    if errors:
        raise RuntimeError(f"Could not compile {material.get_path_name()}: {errors}")
    save(material)


def rain_streak_master(defaults):
    """Rain streaks for the Niagara rain (NS_C2U_Rain): unlit translucent, velocity-aligned
    sprites. The viewer sets RainColor from the daylight and RainOcclusion to a top-down map of
    the first surface hit from the sky around the camera (R = height in cm, RainWindow =
    origin x, y and 1 / size): streak pixels under a roof or a balcony are hidden, so the rain
    never falls indoors, while it keeps falling right outside a doorway."""
    material = get_or_create("M_C2U_RainStreak", unreal.Material, unreal.MaterialFactoryNew)
    EDIT.delete_all_material_expressions(material)
    material.set_editor_properties({
        "blend_mode": unreal.BlendMode.BLEND_TRANSLUCENT,
        "shading_model": unreal.MaterialShadingModel.MSM_UNLIT,
        "two_sided": True,
        "use_material_attributes": False,
        "used_with_niagara_sprites": True,
    })
    graph = Graph(material)
    world = graph.node("WorldPosition")
    window = graph.vector("RainWindow", (0, 0, 0, 0))
    color = graph.vector("RainColor", (0.6, 0.65, 0.7, 0.3))
    occlusion_uv = graph.custom("C2U Rain Occlusion UV", "return (Position.xy - Window.xy) * Window.z;",
                                unreal.CustomMaterialOutputType.CMOT_FLOAT2, Position=world, Window=window)
    roof = graph.sample("RainOcclusion", defaults[0], SAMPLER.SAMPLERTYPE_LINEAR_COLOR, occlusion_uv)
    particle = graph.node("ParticleColor")
    opacity = graph.custom("C2U Rain Opacity", """
float2 c = UV * 2.0 - 1.0;
float across = saturate(1.0 - abs(c.x));
float along = saturate(sin(saturate(UV.y) * 3.14159265));
float shape = across * across * along;
float open = 1.0;
float2 o = (Position.xy - Window.xy) * Window.z;
if (Window.z > 0.0 && all(o > 0.0) && all(o < 1.0))
{
    // Above the first surface seen from the sky: open air. 25 cm soft edge.
    open = saturate((Position.z - Roof) / 25.0 + 0.5);
}
float nearFade = saturate((distance(Position, Camera) - 60.0) / 160.0);
// Fade in and out over the drop's short life (it spawns and dies mid-air in the rain box).
float life = saturate(sin(saturate(Age) * 3.14159265) * 3.0);
return shape * open * nearFade * life * ColorAlpha * ParticleAlpha;
""", unreal.CustomMaterialOutputType.CMOT_FLOAT1,
        UV=graph.node("TextureCoordinate"), Position=world, Window=window, Roof=(roof[0], "R"),
        Camera=graph.node("CameraPositionWS"), ColorAlpha=(color[0], "A"), ParticleAlpha=(particle[0], "A"),
        Age=graph.node("ParticleRelativeTime"))
    soft = graph.node("DepthFade")
    graph.link(opacity, soft, "Opacity")
    graph.link(graph.constant(12.0), soft, "FadeDistance")
    graph.connect(soft, PROP.MP_OPACITY)
    graph.connect(color, PROP.MP_EMISSIVE_COLOR)
    EDIT.layout_material_expressions(material)
    errors = list(EDIT.recompile_material(material))
    if errors:
        raise RuntimeError(f"Could not compile {material.get_path_name()}: {errors}")
    save(material)


def main():
    import os
    only = os.environ.get("C2U_ONLY", "")
    defaults = tuple(load(f'{POM["GLTF_DIRECTORY"]}/{name}') for name in (
        "T_glTFRuntimeOne", "T_glTFRuntimeOne_sRGB", "T_glTFRuntimeNormal",
    ))
    if only and only != "ground":
        {"rain": rain_streak_master, "flood": flood_water_master}[only](defaults)
        return
    collection = POM["weather_collection"]()
    texcoords = load(f'{POM["GLTF_DIRECTORY"]}/MF_GetTexCoords')
    pom = load(POM["POM_FUNCTION"])
    ground_pom = POM["build_master"]("M_C2U_WetGroundPOM", OPAQUE, pom, texcoords, defaults)
    add_wet_layer(ground_pom, collection, ground=True)
    add_wet_layer(standard_master("M_C2U_WetGround"), collection, ground=True)

    waxy = standard_master("M_C2U_WaxyOpaque")
    POM["connect_waxy_opaque"](waxy, collection)
    save_surface_master(waxy)
    opaque = POM["build_master"]("M_C2U_Opaque", OPAQUE, pom, texcoords, defaults, wax_collection=collection)
    save(opaque)
    save(POM["build_two_sided"](opaque))
    if only == "ground":
        return
    add_wet_layer(add_cloth_sheen(standard_master("M_C2U_WetGlove", skeletal=True)), collection, ground=False)
    flood_water_master(defaults)
    rain_streak_master(defaults)


if __name__ == "__main__":
    main()
