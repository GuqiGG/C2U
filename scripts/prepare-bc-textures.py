#!/usr/bin/env python3
"""Prepare external glTF textures as sibling DDS sidecars using Pillow.

Opaque color/data: DXT1 (BC1). Color/data with transparency: DXT5 (BC3).
Normals: DX10 BC5_UNORM (RG/XY), unless alpha or another use requires the
original image. The DDS contains full-size 2D levels through 1x1 and shares
its source image's mtime. Color is sampled as sRGB by the material; data and
normals are linear.
"""

import argparse
import io
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import tempfile
from urllib.parse import unquote, urlsplit

try:
    from PIL import Image, ImageMath
except ImportError:
    sys.exit("Install Pillow with a BC DDS encoder before running this script.")


COLOR_SLOTS = {
    "baseColorTexture", "emissiveTexture", "diffuseTexture",
    "specularColorTexture", "specularGlossinessTexture", "sheenColorTexture",
    "diffuseTransmissionColorTexture",
}
SRGB_TO_LINEAR = [
    c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    for c in (i / 255 for i in range(256))
]
DEVICE_NAME = re.compile(
    r"(?:con|prn|aux|nul|conin\$|conout\$|(?:com|lpt)[1-9¹²³])(?:\..*)?", re.I
)


def external_path(root, uri):
    if not isinstance(uri, str) or not uri:
        raise ValueError("expected a nonempty image URI")
    if uri.lower().startswith("data:"):
        return None
    if any(ord(char) < 32 or ord(char) == 127 for char in uri):
        raise ValueError(f"control character in image URI {uri!r}")
    parts = urlsplit(uri)
    if parts.scheme or parts.netloc or parts.query or parts.fragment:
        raise ValueError(f"expected a local relative image URI, got {uri!r}")
    path = unquote(parts.path, errors="strict")
    components = path.split("/")
    if any(
        not name or name == ".." or (name != "." and name.endswith((".", " ")))
        or DEVICE_NAME.fullmatch(name)
        or any(char in '\\:<>"|?*' or ord(char) < 32 or ord(char) == 127 for char in name)
        for name in components
    ):
        raise ValueError(f"unsafe image URI {uri!r}")
    candidate = root.joinpath(*components)
    if candidate.name.lower().endswith(".c2u.dds") or candidate.is_symlink():
        raise ValueError(f"unsafe image path {candidate}")
    resolved = candidate.resolve(strict=True)
    if not resolved.is_relative_to(root) or not resolved.is_file():
        raise ValueError(f"image must be a regular file within the glTF directory: {uri!r}")
    return resolved


def texture_slots(node):
    for name, value in node.items():
        if name in {"extras", "name"} or not isinstance(value, dict):
            continue
        if name.endswith("Texture") and type(value.get("index")) is int:
            if name.lower().endswith("normaltexture"):
                role = "normal"
            else:
                role = "color" if name in COLOR_SLOTS else "data"
            yield value["index"], role
        else:
            yield from texture_slots(value)


def image_roles(gltf):
    with gltf.open(encoding="utf-8-sig") as stream:
        document = json.load(stream)
    if not isinstance(document, dict):
        raise ValueError("expected a glTF JSON object")
    textures = document.get("textures", [])
    images = document.get("images", [])
    roles = [set() for _ in images]
    for material in document.get("materials", []):
        for texture_index, role in texture_slots(material):
            if not 0 <= texture_index < len(textures):
                raise ValueError(f"invalid texture index {texture_index}")
            texture = textures[texture_index]
            sources = [texture.get("source")]
            for extension in texture.get("extensions", {}).values():
                if isinstance(extension, dict) and "source" in extension:
                    sources.append(extension["source"])
            for source in sources:
                if source is not None:
                    if type(source) is not int or not 0 <= source < len(images):
                        raise ValueError(f"invalid image index {source}")
                    roles[source].add(role)
    return zip(images, roles)


def mip_sizes(size):
    width, height = size
    while True:
        yield width, height
        if width == height == 1:
            return
        width = max(1, width // 2)
        height = max(1, height // 2)


def block_bytes(size, codec):
    width, height = size
    return ((width + 3) // 4) * ((height + 3) // 4) * (8 if codec == "DXT1" else 16)


def dds_header(sizes, codec):
    width, height = sizes[0]
    has_mips = len(sizes) > 1
    flags = 0x81007 | (0x20000 if has_mips else 0)  # CAPS, HEIGHT, WIDTH, PIXELFORMAT, LINEARSIZE
    caps = 0x1000 | (0x400008 if has_mips else 0)  # TEXTURE, and for mips COMPLEX | MIPMAP
    fourcc = b"DX10" if codec == "BC5" else codec.encode("ascii")
    header = (
        b"DDS " + struct.pack("<7I", 124, flags, height, width, block_bytes(sizes[0], codec), 0, len(sizes))
        + bytes(44)  # reserved
        + struct.pack("<II4s5I", 32, 4, fourcc, 0, 0, 0, 0, 0)  # DDS_PIXELFORMAT
        + struct.pack("<5I", caps, 0, 0, 0, 0)
    )
    if codec == "BC5":
        header += struct.pack("<5I", 83, 3, 0, 1, 0)  # BC5_UNORM, TEXTURE2D, one surface
    return header


def encode_blocks(image, codec):
    with io.BytesIO() as stream:
        image.save(stream, format="DDS", pixel_format=codec)
        actual = stream.getvalue()
        fourcc = b"DX10" if codec == "BC5" else codec.encode("ascii")
        offset = 148 if codec == "BC5" else 128
        if (
            actual[:4] != b"DDS " or actual[84:88] != fourcc
            or len(actual) != offset + block_bytes(image.size, codec)
        ):
            raise ValueError(f"unexpected Pillow DDS layout for {codec} at {image.size}")
        return actual[offset:]


def to_color8(channel, scale):
    return ImageMath.lambda_eval(lambda a: a["convert"](a["channel"] * scale + 0.5, "L"), channel=channel)


def linear_to_srgb(channel):
    def transfer(a):
        x = a["channel"]
        high = x > 0.0031308
        return high * (1.055 * x ** (1 / 2.4) - 0.055) + (1 - high) * (12.92 * x)

    return to_color8(ImageMath.lambda_eval(transfer, channel=channel), 255)


def color_mips(image, sizes, role):
    yield image
    if len(sizes) == 1:
        return
    if role != "color":
        # Resizing RGBA as a whole would premultiply independent packed channels.
        channels = image.split()
        for size in sizes[1:]:
            channels = [channel.resize(size, Image.Resampling.BOX) for channel in channels]
            yield Image.merge(image.mode, channels)
        return

    r, g, b, *alpha = image.split()
    channels = [channel.point(SRGB_TO_LINEAR, "F") for channel in (r, g, b)]
    if alpha:
        opacity = alpha[0].point([i / 255 for i in range(256)], "F")
        channels = [ImageMath.lambda_eval(lambda a: a["c"] * a["opacity"], c=c, opacity=opacity) for c in channels]
        channels.append(opacity)
    for size in sizes[1:]:
        channels = [channel.resize(size, Image.Resampling.BOX) for channel in channels]
        if alpha:
            filtered_alpha = channels[3]
            denominator = ImageMath.lambda_eval(lambda a: a["max"](a["alpha"], 1e-8), alpha=filtered_alpha)
            rgb = [ImageMath.lambda_eval(lambda a: a["c"] / a["d"], c=c, d=denominator) for c in channels[:3]]
            yield Image.merge("RGBA", [linear_to_srgb(c) for c in rgb] + [to_color8(filtered_alpha, 255)])
        else:
            yield Image.merge("RGB", [linear_to_srgb(c) for c in channels])


def normal_mips(image, sizes):
    yield image
    if len(sizes) == 1:
        return
    vectors = [channel.point([i / 127.5 - 1 for i in range(256)], "F") for channel in image.split()]
    for size in sizes[1:]:
        vectors = [channel.resize(size, Image.Resampling.BOX) for channel in vectors]
        x, y, z = vectors
        length = ImageMath.lambda_eval(
            lambda a: a["max"]((a["x"] ** 2 + a["y"] ** 2 + a["z"] ** 2) ** 0.5, 1e-8),
            x=x, y=y, z=z,
        )
        xy = [ImageMath.lambda_eval(lambda a: a["v"] / a["n"] + 1, v=v, n=length) for v in (x, y)]
        yield Image.merge("RGB", [to_color8(channel, 127.5) for channel in xy] + [Image.new("L", size, 255)])


def same_source(first, second):
    return os.path.samestat(first, second) and (first.st_size, first.st_mtime_ns) == (second.st_size, second.st_mtime_ns)


def prepare(source, role):
    sidecar = source.with_name(source.name + ".c2u.dds")
    with source.open("rb") as stream, Image.open(stream) as opened:
        before = os.fstat(stream.fileno())
        sizes = list(mip_sizes(opened.size))
        if sidecar.exists() or sidecar.is_symlink():
            existing = sidecar.lstat()
            if not stat.S_ISREG(existing.st_mode):
                raise ValueError(f"sidecar path is not a regular file: {sidecar}")
            if existing.st_mtime_ns == before.st_mtime_ns:
                codecs = ("BC5",) if role == "normal" else ("DXT1", "DXT5")
                with sidecar.open("rb") as cached:
                    prefix = cached.read(148)
                for candidate in codecs:
                    header = dds_header(sizes, candidate)
                    payload = sum(block_bytes(size, candidate) for size in sizes)
                    if prefix.startswith(header) and existing.st_size == len(header) + payload and same_source(before, source.stat()):
                        return "current"
        if opened.mode.startswith("I;16"):
            luminance = to_color8(opened.convert("F"), 255 / 65535)
            if "transparency" in opened.info:
                transparent = opened.info["transparency"]
                alpha = ImageMath.lambda_eval(
                    lambda a: a["convert"]((a["px"] != transparent) * 255, "L"), px=opened.convert("F"),
                )
                rgba = Image.merge("RGBA", (luminance, luminance, luminance, alpha))
            else:
                rgba = luminance.convert("RGBA")
        else:
            rgba = opened.convert("RGBA")
        has_alpha = rgba.getchannel("A").getextrema() != (255, 255)
        if role == "normal" and has_alpha:
            return "skipped (normal has alpha)"
        codec = "BC5" if role == "normal" else "DXT5" if has_alpha else "DXT1"
        image = rgba if has_alpha else rgba.convert("RGB")

    header = dds_header(sizes, codec)

    levels = normal_mips(image, sizes) if role == "normal" else color_mips(image, sizes, role)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=sidecar.parent, prefix=".c2u-dds-", suffix=".tmp", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(header)
            for level in levels:
                stream.write(encode_blocks(level, codec))
        os.utime(temporary, ns=(before.st_atime_ns, before.st_mtime_ns))
        if not same_source(before, source.stat()):
            raise ValueError("source changed during encoding; run the script again")
        os.replace(temporary, sidecar)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    return f"wrote {codec}, {image.width}x{image.height}, {len(sizes)} mips"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="+", type=Path, metavar="GLTF_OR_DIR",
                        help=".gltf paths or directories searched recursively")
    inputs = parser.parse_args().paths
    models = set()
    failed = False
    for path in inputs:
        try:
            root = path.resolve(strict=True)
            if root.is_file() and root.suffix.lower() == ".gltf":
                models.add(root)
            elif root.is_dir():
                matches = {
                    child.resolve() for child in root.rglob("*")
                    if child.suffix.lower() == ".gltf" and child.is_file() and not child.is_symlink()
                }
                local_models = {model for model in matches if model.is_relative_to(root)}
                if not local_models:
                    raise ValueError("directory contains no local glTF files")
                models.update(local_models)
            else:
                raise ValueError("expected a .gltf file or directory")
        except (OSError, ValueError, RuntimeError) as error:
            print(f"{path}: {error}", file=sys.stderr)
            failed = True

    jobs = {}
    for model in sorted(models):
        try:
            images = list(image_roles(model))
        except (OSError, ValueError, TypeError, AttributeError) as error:
            print(f"{model}: {error}", file=sys.stderr)
            failed = True
            continue
        for image, roles in images:
            try:
                if "uri" not in image:
                    continue
                source = external_path(model.parent, image["uri"])
                if source is not None:
                    jobs.setdefault(source, set()).update(roles)
            except (OSError, ValueError, TypeError, RuntimeError) as error:
                print(f"{model}: {error}", file=sys.stderr)
                failed = True

    for source, roles in sorted(jobs.items()):
        try:
            if len(roles) > 1:
                result = f"skipped (conflicting uses: {', '.join(sorted(roles))})"
            else:
                result = prepare(source, next(iter(roles), "data"))
            print(f"{source}: {result}")
        except (OSError, ValueError, RuntimeError, Image.DecompressionBombError) as error:
            print(f"{source}: {error}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
