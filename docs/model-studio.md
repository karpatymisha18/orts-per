# OpenRTS Model Studio

OpenRTS Model Studio is the model-conversion workbench. Its first backend milestone
uses the existing OpenRTS glTF importer and the MSTS shape writer; it does not
introduce a replacement game model format.

## Direct OMSI 2 import and GLB/glTF fallback

Build the `openrts_model_studio` target with the rest of the project. The
executable is named `openrts-model-studio.exe` on Windows.

```text
openrts-model-studio scenery.o3d\nopenrts-model-studio scenery.sco\nopenrts-model-studio vehicle.cfg\nopenrts-model-studio crossing.glb
openrts-model-studio crossing.glb --out D:\\RTS\\GLOBAL\\SHAPES --name crossing --scale 1
openrts-model-studio vehicle.gltf --out output --scale 0.01
```

For a `.gltf` file, its external buffer and image files must remain beside it
at the relative paths referenced by the glTF document. The importer reads
external buffers; the first shape-writer milestone currently emits untextured
geometry.

## Current limitations (intentional)

- Static triangle geometry only; the nearest LOD (level 0) is written.
- Apply object transforms in Blender or 3ds Max before export. A non-identity
  node or parent transform is rejected rather than silently misplaced.
- Materials, texture images, alpha modes, animation channels and node hierarchy
  are not written yet. The exporter prints warnings for omitted features.
- The output is an MSTS/OpenRTS `.S` plus `.SD`, not OMSI's `.O3D`.

## Planned stages

1. Export all material groups and convert embedded/external PNG/JPEG textures
   to ACE, preserving alpha/cutout/blended material intent.
2. Write the node hierarchy and pivots to MSTS matrices.
3. Preserve LOD groups and distances.
4. Export rigid node animations and wheel metadata.
5. Add the graphical viewport, hierarchy, material inspector and export
   controls. Add direct `.3DS` import after the GLB path is verified.

The ZDS route converter remains a separate executable and its existing
conversion path is unchanged.
