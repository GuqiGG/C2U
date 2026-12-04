// Block-compresses the textures of runtime-imported models, as CS2 stores them.
//
// glTFRuntime creates every texture as uncompressed BGRA8 (a 4096 map with mips is ~85 MB).
// The viewer runs on the editor binaries, so the engine's texture compressor is available:
// each texture is rebuilt from its pixels as DXT1/DXT5 (color, masks) or BC5 (normals),
// 1/4 to 1/8 of the memory. The texture source is keyed by its content hash, so the derived
// data cache returns the compressed result on later runs without compressing again.
// Packaged builds (no editor) keep the uncompressed textures: they need export-time
// compression instead.

#pragma once

#include "CoreMinimal.h"

class UObject;

namespace C2U
{
	// Replaces the uncompressed textures referenced by the mesh's dynamic material instances.
	// Mesh is a UStaticMesh or USkeletalMesh. Returns the number of textures replaced.
	int32 CompressMeshTextures(UObject* Mesh);
}
