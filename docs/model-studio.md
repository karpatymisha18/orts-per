# OpenRTS Model Studio

OpenRTS Model Studio imports OMSI 2 model assets directly and exports them to the
MSTS/OpenRTS `.S` + `.SD` shape format. It also retains the existing GLB/glTF
import path. It does not replace the game's model format.

## Direct OMSI 2 import

Build the `openrts_model_studio` target with the rest of the project. On Windows
the executable is `openrts-model-studio.exe`.

```text
openrts-model-studio scenery.o3d
openrts-model-studio scenery.sco
openrts-model-studio model.cfg
openrts-model-studio crossing.glb
openrts-model-studio vehicle.gltf --out output --scale 0.01
```

- `.O3D`: reads supported binary versions 1, 3, 4, 5 and 7, triangle indices,
  vertex positions, normals, UV coordinates, embedded material records, pivot
  records and the documented vertex scrambling used by version 4 and later.
- `.SCO` / `.CFG`: reads `[mesh]` entries and imports the referenced O3D
  meshes from paths relative to the config file.
- Encrypted/protected O3D files are rejected explicitly. The importer does not
  guess or bypass encryption keys.

## Current limitations

- Config-level mesh transforms, LOD selection, visibility conditions, animation
  commands, lights and advanced material blocks are not applied yet.
- O3D material records are read, but their material indices/properties are not
  yet mapped to MSTS shader states. Vertex normals are regenerated from geometry;
  original per-vertex normals are not yet preserved. Textures are not converted to ACE yet.
- Skeletal animation/bone weights are detected but not transferred.
- For GLB/glTF, only static geometry in the nearest LOD is exported. Non-identity
  node transforms are rejected rather than silently misplaced.
- The output is MSTS/OpenRTS `.S` plus `.SD`, not OMSI's `.O3D`.

## Next stages

1. Apply SCO/CFG mesh transforms, LOD groups, visibility and animation commands.
2. Map O3D/CFG materials and convert referenced BMP/DDS/TGA textures to ACE,
   preserving alpha, night maps, bump maps and environment maps where possible.
3. Preserve mesh pivots, bones and supported animation channels.
4. Add the graphical viewport, hierarchy, material inspector and export controls.

The ZDS route converter remains a separate executable and its conversion path
is unchanged.
