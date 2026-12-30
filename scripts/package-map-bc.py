"""Package local DDS sidecars for maps/<map>/ under the BC download endpoint."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
from tempfile import TemporaryDirectory
from zipfile import ZIP_STORED, ZipFile


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def package(cache, output, name):
    directory = (cache / name).resolve(strict=True)
    gltf = directory / (name + ".gltf")
    with gltf.open(encoding="utf-8-sig") as stream:
        scene = json.load(stream)
    entries = {}
    for image in scene.get("images", []):
        uri = image.get("uri", "")
        if not uri or re.search(r'[\\:%<>"|?*#\x00-\x1f\x7f]', uri):
            continue
        parts = uri.split("/")
        if any(not part or part.endswith((".", " ")) for part in parts):
            continue
        source = directory.joinpath(*parts)
        dds = source.with_name(source.name + ".c2u.dds")
        if not dds.is_file():
            continue
        for path in (source, dds):
            if path.is_symlink() or not path.resolve(strict=True).is_relative_to(directory):
                raise ValueError(f"Unexpected texture path: {path}")
        with dds.open("rb") as stream:
            header = stream.read(128)
        if len(header) != 128 or header[:4] != b"DDS ":
            raise ValueError(f"Invalid DDS sidecar: {dds}")
        height, width = struct.unpack_from("<II", header, 12)
        # The runtime retains the source texture for small or non-block-aligned images.
        if not (4 <= width <= 16384 and 4 <= height <= 16384) or width % 4 or height % 4:
            continue
        if source.stat().st_mtime_ns != dds.stat().st_mtime_ns:
            raise ValueError(f"Stale DDS sidecar: {dds}")
        entries.setdefault(uri.casefold(), (uri, source, dds))
    if not entries:
        raise ValueError(f"No DDS sidecars for {name}. Prepare BC textures first.")

    destination = output / "maps" / name
    destination.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="build-", dir=destination) as temporary:
        staging = Path(temporary)
        archive = staging / (name + ".zip")
        index = {"version": 1, "textures": []}
        with ZipFile(archive, "w", compression=ZIP_STORED) as bundle:
            for uri, source, dds in entries.values():
                index["textures"].append({"source": uri, "sourceSha256": sha256(source), "sha256": sha256(dds)})
                bundle.write(dds, uri + ".c2u.dds")
            bundle.writestr("index.json", json.dumps(index, ensure_ascii=False, separators=(",", ":")))
        manifest = {"version": 1, "map": name, "gltfSha256": sha256(gltf),
                    "file": archive.name, "sha256": sha256(archive), "size": archive.stat().st_size}
        manifest_path = staging / "manifest.json"
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        os.replace(archive, destination / archive.name)
        os.replace(manifest_path, destination / "manifest.json")
    print(f"{name}: {len(entries)} sidecars, {manifest['size'] / (1024 * 1024):.1f} MiB -> {destination}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("maps", nargs="+", type=str.lower)
    parser.add_argument("--cache", type=Path, default=Path(os.environ["LOCALAPPDATA"]) / "C2U" / "maps")
    parser.add_argument("--output", type=Path, default=Path("target/bccompress"))
    args = parser.parse_args()
    for name in dict.fromkeys(args.maps):
        if not re.fullmatch(r"[a-z0-9_]+", name):
            parser.error(f"invalid map name: {name}")
        package(args.cache, args.output, name)


if __name__ == "__main__":
    main()
