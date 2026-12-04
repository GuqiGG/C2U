"""Rebuild the two player material graphs in C2URenderer with UE Python."""

import math
from pathlib import Path
import struct
import tempfile
import zlib

import unreal


ASSET_DIRECTORY = "/Game/C2U/Characters"
EDIT = unreal.MaterialEditingLibrary
PROP = unreal.MaterialProperty


def build_weave():
    name = "T_C2U_PlayerWeaveNormal"
    asset_path = f"{ASSET_DIRECTORY}/{name}"
    if unreal.EditorAssetLibrary.does_asset_exist(asset_path):
        return unreal.load_asset(asset_path)

    size = 32
    phases = [2.0 * math.pi * index / size for index in range(size)]
    pixels = bytearray()
    for y in phases:
        pixels.append(0)  # PNG row filter
        for x in phases:
            nx = 0.58 * math.cos(x) * math.sin(y)
            ny = 0.58 * math.sin(x) * math.cos(y)
            nz = math.sqrt(1.0 - nx * nx - ny * ny)
            pixels.extend(round((channel + 1.0) * 127.5) for channel in (nx, ny, nz))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    png = bytes.fromhex("89504e470d0a1a0a")
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b"")
    with tempfile.TemporaryDirectory(prefix="c2u-weave-") as folder:
        source = Path(folder) / f"{name}.png"
        source.write_bytes(png)
        task = unreal.AssetImportTask()
        task.set_editor_properties({
            "filename": source.as_posix(), "destination_path": ASSET_DIRECTORY,
            "automated": True, "save": False,
        })
        unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
        texture = unreal.load_asset(asset_path)
    if not isinstance(texture, unreal.Texture2D):
        raise RuntimeError(f"Could not import {asset_path}")
    texture.set_editor_properties({
        "compression_settings": unreal.TextureCompressionSettings.TC_NORMALMAP,
        "srgb": False,
        "lod_group": unreal.TextureGroup.TEXTUREGROUP_CHARACTER_NORMAL_MAP,
    })
    save(texture)
    return texture


def save(asset):
    if not unreal.EditorAssetLibrary.save_loaded_asset(asset, only_if_is_dirty=False):
        raise RuntimeError(f"Could not save {asset.get_path_name()}")
    unreal.log(f"C2U player asset saved: {asset.get_path_name()}")


def build_material(name, *, weave_texture=None):
    path = f"{ASSET_DIRECTORY}/{name}"
    if unreal.EditorAssetLibrary.does_asset_exist(path):
        material = unreal.load_asset(path)
    else:
        material = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
            name, ASSET_DIRECTORY, unreal.Material, unreal.MaterialFactoryNew()
        )
    if not isinstance(material, unreal.Material):
        raise RuntimeError(f"Expected a material at {path}")

    lens = weave_texture is None
    EDIT.delete_all_material_expressions(material)
    material.set_editor_property("shading_model", (
        unreal.MaterialShadingModel.MSM_CLEAR_COAT if lens else unreal.MaterialShadingModel.MSM_DEFAULT_LIT
    ))

    def node(expression, **properties):
        result = EDIT.create_material_expression(material, getattr(unreal, f"MaterialExpression{expression}"))
        if properties:
            result.set_editor_properties(properties)
        return result

    def parameter(name, value):
        return node("ScalarParameter", parameter_name=name, default_value=value)

    def link(source, target, input_name):
        if not EDIT.connect_material_expressions(source, "", target, input_name):
            raise RuntimeError(f"Could not connect {source.get_name()} and {target.get_name()}.{input_name}")

    def output(source, prop):
        if not EDIT.connect_material_property(source, "", prop):
            raise RuntimeError(f"Could not connect {prop} on {path}")

    base_color = node("VectorParameter", parameter_name="Color", default_value=unreal.LinearColor(0.18, 0.18, 0.18, 1))
    metallic = parameter("Metallic", 0.0)
    roughness = parameter("Roughness", 0.60)
    specular = parameter("Specular", 0.45)
    material.set_editor_property("use_material_attributes", lens)
    if lens:
        # Smoked backing supports the opaque reflection path while the coating gives a tight dielectric highlight.
        attributes = node("MakeMaterialAttributes")
        for name, source in (
            ("BaseColor", base_color), ("Metallic", metallic), ("Roughness", roughness), ("Specular", specular),
            ("ClearCoat", node("Constant", r=1.0)), ("ClearCoatRoughness", parameter("CoatRoughness", 0.10)),
        ):
            link(source, attributes, name)
        output(attributes, PROP.MP_MATERIAL_ATTRIBUTES)
    else:
        output(base_color, PROP.MP_BASE_COLOR)
        output(metallic, PROP.MP_METALLIC)
        output(roughness, PROP.MP_ROUGHNESS)
        output(specular, PROP.MP_SPECULAR)
        # The normal texture uses filtered mips so cloth stays stable in motion.
        uv = node("TextureCoordinate", u_tiling=72.0, v_tiling=88.0)
        weave = node("TextureSample", texture=weave_texture,
                     sampler_type=unreal.MaterialSamplerType.SAMPLERTYPE_NORMAL)
        link(uv, weave, "UVs")
        normal = node("LinearInterpolate")
        link(node("Constant3Vector", constant=unreal.LinearColor(0, 0, 1, 1)), normal, "A")
        link(weave, normal, "B")
        link(parameter("WeaveStrength", 0.0), normal, "Alpha")
        output(normal, PROP.MP_NORMAL)

    EDIT.layout_material_expressions(material)
    errors = list(EDIT.recompile_material(material))
    if errors:
        raise RuntimeError(f"Could not compile {path}: {errors}")
    save(material)


if __name__ == "__main__":
    build_material("M_C2U_Player", weave_texture=build_weave())
    build_material("M_C2U_PlayerLens")
