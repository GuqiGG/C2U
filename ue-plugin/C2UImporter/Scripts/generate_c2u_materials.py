"""Generate the C2U glTF materials in C2URenderer with UE 5.8 Python.

Run from the editor with PythonScriptPlugin enabled, or use UnrealEditor-Cmd
with -EnablePlugins=PythonScriptPlugin -run=pythonscript -script=<absolute path>.
Pass the script path with forward slashes on Windows. Rerunning regenerates
these material graphs and updates their two-sided instances in place.
"""

import unreal


ASSET_DIRECTORY = "/Game/C2U/Materials"
GLTF_DIRECTORY = "/glTFRuntime"
POM_FUNCTION = "/Engine/Functions/Engine_MaterialFunctions01/Texturing/ParallaxOcclusionMapping"
HEIGHT_RATIO = 0.02
MIN_STEPS = 8.0
MAX_STEPS = 24.0
EDIT = unreal.MaterialEditingLibrary
PROP = unreal.MaterialProperty
SAMPLER = unreal.MaterialSamplerType


WETNESS = "C2UWetness"
WAXY_WET_REFLECTIONS = "C2UWaxyWetReflections"


def weather_collection():
    collection = get_or_create(
        "MPC_C2U_Weather", unreal.MaterialParameterCollection, unreal.MaterialParameterCollectionFactoryNew,
    )
    # Preserve the parameter GUID on reruns, including any previously saved graphs.
    parameters = list(collection.get_editor_property("scalar_parameters"))
    names = {str(parameter.get_editor_property("parameter_name")) for parameter in parameters}
    missing = {WETNESS, WAXY_WET_REFLECTIONS} - names
    if missing:
        for name in sorted(missing):
            parameter = unreal.CollectionScalarParameter()
            parameter.set_editor_properties({"parameter_name": name, "default_value": 0.0})
            parameters.append(parameter)
        collection.set_editor_property("scalar_parameters", parameters)
        save(collection)
    return collection


def load(path):
    asset = unreal.load_asset(path)
    if asset is None:
        raise RuntimeError(f"Required asset is missing: {path}")
    return asset


def get_or_create(name, asset_class, factory):
    path = f"{ASSET_DIRECTORY}/{name}"
    if unreal.EditorAssetLibrary.does_asset_exist(path):
        asset = load(path)
    else:
        asset = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
            name, ASSET_DIRECTORY, asset_class, factory()
        )
    if not isinstance(asset, asset_class):
        raise RuntimeError(f"Expected {asset_class.__name__} at {path}")
    return asset


def save(asset):
    if not unreal.EditorAssetLibrary.save_loaded_asset(asset, only_if_is_dirty=False):
        raise RuntimeError(f"Could not save {asset.get_path_name()}")
    unreal.log(f"C2U material saved: {asset.get_path_name()}")


class Graph:
    def __init__(self, material):
        self.material = material

    def node(self, expression, **properties):
        cls = getattr(unreal, f"MaterialExpression{expression}")
        node = EDIT.create_material_expression(self.material, cls)
        if properties:
            node.set_editor_properties(properties)
        return node, ""

    def link(self, source, target, input_name=""):
        node, output = source
        if not EDIT.connect_material_expressions(node, output, target[0], input_name):
            raise RuntimeError(f"Failed to connect {node.get_name()}.{output} to {target[0].get_name()}.{input_name}")

    def connect(self, source, prop):
        if not EDIT.connect_material_property(*source, prop):
            raise RuntimeError(f"Failed to connect {prop} on {self.material.get_name()}")

    def function(self, function, **inputs):
        call = self.node("MaterialFunctionCall")
        call[0].set_material_function(function)
        for input_name, source in inputs.items():
            self.link(source, call, input_name)
        return call

    def scalar(self, name, default, group="glTF"):
        return self.node("ScalarParameter", parameter_name=name, default_value=default, group=group)

    def vector(self, name, value):
        return self.node("VectorParameter", parameter_name=name, default_value=unreal.LinearColor(*value), group="glTF")

    def constant(self, value):
        return self.node("Constant", r=value)

    def color(self, rgba):
        return self.node("Constant4Vector", constant=unreal.LinearColor(*rgba))

    def math(self, expression, **inputs):
        node = self.node(expression)
        for input_name, source in inputs.items():
            self.link(source, node, input_name)
        return node

    def custom(self, description, code, output_type, **inputs):
        pins = []
        for name in inputs:
            pin = unreal.CustomInput()
            pin.set_editor_property("input_name", name)
            pins.append(pin)
        node = self.node("Custom", description=description, code=code, output_type=output_type, inputs=pins)
        for name, source in inputs.items():
            self.link(source, node, name)
        return node

    def texcoords(self, prefix, function):
        # glTFRuntime injects RGBA as the one-hot weights for UV0 through UV3.
        selection = self.vector(f"{prefix}TexCoord", (1, 0, 0, 0))
        return self.function(function, **{
            "Offset": self.vector(f"{prefix}Offset", (0, 0, 0, 0)),
            "Scale": self.vector(f"{prefix}Scale", (1, 1, 1, 1)),
            "Rotation": self.scalar(f"{prefix}Rotation", 0),
            **{f"In{index}": (selection[0], channel) for index, channel in enumerate("RGBA")},
        })

    def sample(self, name, texture, sampler, uv, texture_object=None):
        if texture_object is None:
            sample = self.node(
                "TextureSampleParameter2D", parameter_name=name, texture=texture,
                sampler_type=sampler, group="glTF",
            )
        else:
            sample = self.node("TextureSample", texture=texture, sampler_type=sampler)
            self.link(texture_object, sample, "Tex")
        self.link(uv, sample, "UVs")
        return sample

    def wetness_input(self, name, source):
        # Keep the dry shading outputs accessible where the wet surface layer will be inserted.
        node = self.node(
            "NamedRerouteDeclaration", name=name,
            node_color=unreal.LinearColor(0.12, 0.42, 0.64, 1.0),
        )
        self.link(source, node)
        return node


def waxy_wet_reflections(graph, collection, surface, *, dry_color, dry_roughness, dry_normal):
    geometry_normal = graph.node("VertexNormalWS")
    position = graph.node("WorldPosition")
    wax = graph.node("CollectionParameter", collection=collection, parameter_name=WAXY_WET_REFLECTIONS)
    up = graph.custom(
        "C2U Surface Slope", "return smoothstep(0.25, 0.90, GeomNormal.z);",
        unreal.CustomMaterialOutputType.CMOT_FLOAT1, GeomNormal=geometry_normal,
    )
    # Wet walls retain diffuse texture while their reflections use a smoother normal.
    # Continuous world-space variation avoids visible seams across neighboring map slots.
    film = graph.custom(
        "C2U Waxy Wet Film", """
if (Enabled <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
float3 p = Position * 0.008;
float variation = 0.5 + 0.22 * sin(dot(p, float3(1.1, 0.7, 0.45)))
    + 0.18 * sin(dot(p, float3(-0.7, 1.6, 0.8)));
float film = saturate(Enabled) * smoothstep(-0.65, -0.15, GeomNormal.z);
// Keep floor detail beneath the wet film on upward-facing faces and slopes.
float floorWeight = smoothstep(0.02, 0.25, GeomNormal.z);
float floorRoughness = lerp(0.17, 0.23, Up) + 0.04 * variation;
float floorFlattening = lerp(0.39, 0.28, Up) + 0.08 * variation;
return float4(film, lerp(0.024 + 0.020 * variation, floorRoughness, floorWeight),
    lerp(0.90 + 0.05 * variation, floorFlattening, floorWeight), lerp(0.32, 0.0, floorWeight));
""",
        unreal.CustomMaterialOutputType.CMOT_FLOAT4,
        Enabled=wax, GeomNormal=geometry_normal, Position=position, Up=up,
    )
    # The optional polish adds a directional mirror response and suppresses micro-normals.
    film_weight = graph.node("ComponentMask", r=True)
    film_roughness = graph.node("ComponentMask", g=True)
    film_normal = graph.node("ComponentMask", b=True)
    film_metallic = graph.node("ComponentMask", a=True)
    for channel in (film_weight, film_roughness, film_normal, film_metallic):
        graph.link(film, channel)

    def blend(a, b, weight):
        return graph.math("LinearInterpolate", A=a, B=b, Alpha=weight)

    surface_color, surface_roughness, surface_normal, surface_specular, surface_metallic = surface
    floor_weight = graph.custom("C2U Floor Blend", "return smoothstep(0.02, 0.25, GeomNormal.z);",
        unreal.CustomMaterialOutputType.CMOT_FLOAT1, GeomNormal=geometry_normal)
    wax_color = graph.math("Multiply", A=dry_color, B=blend(graph.constant(0.88), graph.constant(0.96), floor_weight))
    wax_roughness = graph.math("Min", A=dry_roughness, B=film_roughness)
    wax_specular = graph.math("Max", A=surface_specular, B=blend(graph.constant(0.88), graph.constant(0.56), floor_weight))
    flat_normal = graph.node("Constant3Vector", constant=unreal.LinearColor(0, 0, 1, 1))
    wax_normal = blend(dry_normal, flat_normal, film_normal)
    return (
        blend(surface_color, wax_color, film_weight),
        blend(surface_roughness, wax_roughness, film_weight),
        blend(surface_normal, wax_normal, film_weight),
        blend(surface_specular, wax_specular, film_weight),
        blend(surface_metallic, graph.math("Max", A=surface_metallic, B=film_metallic), film_weight),
    )


WAXY_SURFACE_PROPERTIES = (PROP.MP_BASE_COLOR, PROP.MP_ROUGHNESS, PROP.MP_NORMAL, PROP.MP_SPECULAR, PROP.MP_METALLIC)


def connect_waxy_opaque(material, collection):
    graph = Graph(material)
    surface = tuple((EDIT.get_material_property_input_node(material, prop),
                     EDIT.get_material_property_input_node_output_name(material, prop))
                    for prop in WAXY_SURFACE_PROPERTIES)
    waxed_surface = waxy_wet_reflections(graph, collection, surface, dry_color=surface[0], dry_roughness=surface[1], dry_normal=surface[2])
    for prop, output in zip(WAXY_SURFACE_PROPERTIES, waxed_surface):
        graph.connect(output, prop)


def channel(source, name):
    return source[0], name


def parallax_offset(graph, orm_texture, orm_uv, pom_function):
    height = graph.scalar("C2UPOMHeightRatio", HEIGHT_RATIO, "C2U Parallax")
    pom = graph.function(pom_function, **{
        "Heightmap Texture": orm_texture,
        "Height Ratio": height,
        "Min Steps": graph.constant(MIN_STEPS),
        "Max Steps": graph.constant(MAX_STEPS),
        "UVs": orm_uv,
        # The engine ray starts at 1 and hits when ray height drops below the sample.
        "Heightmap Channel": graph.color((0, 0, 0, 1)),
        "Reference Plane": graph.constant(0.5),
    })
    return graph.custom(
        "C2U Parallax Offset", "return Height > 0.0 ? Offset : float2(0.0, 0.0);",
        unreal.CustomMaterialOutputType.CMOT_FLOAT2,
        Height=height, Offset=channel(pom, "Offset Only"),
    )


def build_master(name, blend, pom_function, uv_function, defaults, *, wax_collection=None):
    material = get_or_create(name, unreal.Material, unreal.MaterialFactoryNew)
    EDIT.delete_all_material_expressions(material)
    material.set_editor_properties({
        "blend_mode": blend,
        "two_sided": False,
        "use_material_attributes": False,
        "tangent_space_normal": True,
    })
    if blend == unreal.BlendMode.BLEND_MASKED:
        material.set_editor_property("opacity_mask_clip_value", 0.5)
    if blend == unreal.BlendMode.BLEND_TRANSLUCENT:
        material.set_editor_property("translucency_lighting_mode", unreal.TranslucencyLightingMode.TLM_SURFACE_PER_PIXEL_LIGHTING)

    graph = Graph(material)
    white, white_srgb, flat_normal = defaults
    orm_prefix = "metallicRoughness"
    orm_uv = graph.texcoords(orm_prefix, uv_function)
    orm_texture = graph.node(
        "TextureObjectParameter", parameter_name=f"{orm_prefix}Texture", texture=white,
        sampler_type=SAMPLER.SAMPLERTYPE_LINEAR_COLOR, group="glTF",
    )
    offset = parallax_offset(graph, orm_texture, orm_uv, pom_function)

    def shifted_uv(uv):
        return graph.math("Add", A=uv, B=offset)

    def texture(prefix, default, sampler):
        uv = graph.texcoords(prefix, uv_function)
        return graph.sample(f"{prefix}Texture", default, sampler, shifted_uv(uv))

    base_color_texture = texture("baseColor", white_srgb, SAMPLER.SAMPLERTYPE_COLOR)
    orm = graph.sample("metallicRoughnessTexture", white, SAMPLER.SAMPLERTYPE_LINEAR_COLOR, shifted_uv(orm_uv), orm_texture)
    normal_texture = texture("normal", flat_normal, SAMPLER.SAMPLERTYPE_NORMAL)
    occlusion = texture("occlusion", white, SAMPLER.SAMPLERTYPE_LINEAR_COLOR)
    emissive = texture("emissive", white_srgb, SAMPLER.SAMPLERTYPE_COLOR)

    base_factor = graph.vector("baseColorFactor", (1, 1, 1, 1))
    vertex_color = graph.node("VertexColor")
    use_vertex_colors = graph.scalar("bUseVertexColors", 0)
    vertex_rgb = graph.math("LinearInterpolate", A=graph.constant(1), B=vertex_color, Alpha=use_vertex_colors)
    base_color = graph.math("Multiply", A=base_color_texture, B=base_factor)
    base_color = graph.math("Multiply", A=base_color, B=vertex_rgb)
    roughness = graph.math("Multiply", A=channel(orm, "G"), B=graph.scalar("roughnessFactor", 1))
    metallic = graph.math("Multiply", A=channel(orm, "B"), B=graph.scalar("metallicFactor", 1))
    normal_scale = graph.vector("normalTexScale", (1, 1, 1, 1))
    normal = graph.node("Normalize")
    graph.link(graph.math("Multiply", A=normal_texture, B=normal_scale), normal)
    emission = graph.math("Multiply", A=emissive, B=graph.vector("emissiveFactor", (0, 0, 0, 1)))
    emission = graph.math("Multiply", A=emission, B=graph.scalar("emissiveStrength", 1))

    graph.connect(graph.wetness_input("Dry Base Color", base_color), PROP.MP_BASE_COLOR)
    graph.connect(graph.wetness_input("Dry Roughness", roughness), PROP.MP_ROUGHNESS)
    graph.connect(graph.wetness_input("Dry Normal", normal), PROP.MP_NORMAL)
    graph.connect(metallic, PROP.MP_METALLIC)
    graph.connect(channel(occlusion, "R"), PROP.MP_AMBIENT_OCCLUSION)
    graph.connect(emission, PROP.MP_EMISSIVE_COLOR)
    graph.connect(graph.scalar("specularFactor", 0), PROP.MP_SPECULAR)

    if blend != unreal.BlendMode.BLEND_OPAQUE:
        vertex_alpha = graph.math("LinearInterpolate", A=graph.constant(1), B=channel(vertex_color, "A"), Alpha=use_vertex_colors)
        opacity = graph.math("Multiply", A=channel(base_color_texture, "A"), B=channel(base_factor, "A"))
        opacity = graph.math("Multiply", A=opacity, B=vertex_alpha)
        if blend == unreal.BlendMode.BLEND_MASKED:
            mask = graph.custom(
                "glTF Alpha Cutoff", "return Opacity >= Cutoff ? 1.0 : 0.0;",
                unreal.CustomMaterialOutputType.CMOT_FLOAT1,
                Opacity=opacity, Cutoff=graph.scalar("alphaCutoff", 0.5),
            )
            graph.connect(mask, PROP.MP_OPACITY_MASK)
        else:
            graph.connect(opacity, PROP.MP_OPACITY)

    if wax_collection is not None:
        connect_waxy_opaque(material, wax_collection)
    compile_material(material)
    return material


def compile_material(material):
    EDIT.layout_material_expressions(material)
    errors = list(EDIT.recompile_material(material))
    if errors:
        raise RuntimeError(f"Could not compile {material.get_path_name()}: {errors}")


def build_two_sided(master):
    name = f"{master.get_name()}_TwoSided"
    instance = get_or_create(name, unreal.MaterialInstanceConstant, unreal.MaterialInstanceConstantFactoryNew)
    EDIT.set_material_instance_parent(instance, master)
    overrides = instance.get_editor_property("base_property_overrides")
    overrides.set_editor_properties({"override_two_sided": True, "two_sided": True})
    instance.set_editor_property("base_property_overrides", overrides)
    EDIT.update_material_instance(instance)
    return instance


def main():
    pom = load(POM_FUNCTION)
    texcoords = load(f"{GLTF_DIRECTORY}/MF_GetTexCoords")
    defaults = tuple(load(f"{GLTF_DIRECTORY}/{name}") for name in (
        "T_glTFRuntimeOne", "T_glTFRuntimeOne_sRGB", "T_glTFRuntimeNormal",
    ))
    blends = (
        ("Opaque", unreal.BlendMode.BLEND_OPAQUE),
        ("Masked", unreal.BlendMode.BLEND_MASKED),
        ("Translucent", unreal.BlendMode.BLEND_TRANSLUCENT),
    )
    collection = weather_collection()
    generated = []
    for suffix, blend in blends:
        master = build_master(f"M_C2U_{suffix}", blend, pom, texcoords, defaults,
                              wax_collection=collection if suffix == "Opaque" else None)
        generated.extend((master, build_two_sided(master)))
    for asset in generated:
        save(asset)


if __name__ == "__main__":
    main()
