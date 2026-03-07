# skp2glb – SketchUp to glTF binary converter

This document is the main reference for the DrawDown converter: build, behaviour, **what is converted**, **what is not converted**, and where to extend it. For the full app (frontend, backend, converter), see the [root README](../README.md). For how the server invokes the converter, see the [backend README](../backend/README.md).

---

## 1. Overview and purpose

**skp2glb** converts a single SketchUp `.skp` file to a glTF 2.0 binary (`.glb`) using the Trimble SketchUp C API. Input is one `.skp` file path; output is one `.glb` file path. It is typically invoked by the DrawDown backend (see `CONVERTER_EXE` in the backend README) and can also be run from the command line for testing or batch conversion.

---

## 2. Requirements and build

### Prerequisites

- **OS:** Windows (SDK is Windows-only).
- **Build system:** CMake 3.16 or later, C++17.
- **Compiler:** Visual Studio 2022 (or compatible) with workload **Desktop development with C++** (64-bit).
- **SketchUp Desktop SDK:** Required. Download from the Trimble developer site, e.g. [SketchUp SDK](https://developer.trimble.com/docs/sketchup/tools/sdk/) or the [SketchUp SDK installer](https://extensions.sketchup.com/sketchup-sdk). Extract to a folder that will be used as `SKETCHUP_SDK_ROOT`.

### SDK layout

Set **`SKETCHUP_SDK_ROOT`** to the SDK root directory. That directory must contain:

- **Headers:** `headers/` (e.g. `headers/SketchUpAPI/sketchup.h`). [CMakeLists.txt](CMakeLists.txt) uses `SKETCHUP_SDK_ROOT/headers` for includes.
- **Libraries and DLLs:** Either:
  - `lib/x64/` and `bin/x64/` (older SDK layout), or  
  - `binaries/sketchup/x64/` (2026-style layout).

If your SDK uses `include/` instead of `headers/`, adjust `SDK_INC` in [CMakeLists.txt](CMakeLists.txt) accordingly.

### Build steps

**Using the batch script (recommended):**

```cmd
set SKETCHUP_SDK_ROOT=C:\Path\To\SketchUpSDK
cd converter
build.bat
```

**Manual:**

```cmd
cd converter
mkdir build
cd build
cmake .. -DSKETCHUP_SDK_ROOT="C:/path/to/SketchUpSDK" -G "Visual Studio 17 2022" -A x64
cmake --build . --config Release
```

Output: **`build/Release/skp2glb.exe`**.

### Runtime DLLs

The executable loads **SketchUpAPI.dll** and **SketchUpCommonPreferences.dll** at runtime. They must be on the DLL search path. On Windows, [main.cpp](src/main.cpp) calls `SetDllDirectory` to the directory containing the executable, so placing the DLLs in the same folder as `skp2glb.exe` (e.g. `build/Release/`) is sufficient. The CMake script can optionally copy them from the SDK `bin/x64` (or `binaries/sketchup/x64`) into the target directory via a POST_BUILD step when available.

---

## 3. Command-line interface

- **Usage:** `skp2glb <input.skp> <output.glb>`  
  Exactly two arguments: input path and output path.

- **Exit codes:**  
  - **0** – success.  
  - **1** – failure (wrong argument count, model load failure, no geometry extracted, or glTF write failure).

- **Output:** All errors are written to **stderr**. There is no progress output or logging to stdout.

---

## 4. High-level pipeline

Conversion runs in these stages:

1. **Initialize** – `SUInitialize`, load model with `SUModelCreateFromFileWithStatus`, create `SUTextureWriter`, get root `SUEntitiesRef` and model layers.
2. **Geometry collection** – Traverse entities (faces, groups, component instances) and bucket triangulated face geometry by (layer, material). Collect placed image entities as quads. Collect line segments (with per-edge color) from curves and standalone edges.
3. **glTF build** – Build a single tinygltf Model: one buffer, accessors/bufferViews, materials (with textures and images), one mesh per layer plus one mesh for lines, one scene with one node per mesh. Write to file as GLB.

```mermaid
flowchart LR
  subgraph input [Input]
    SKP[.skp file]
  end
  subgraph init [Init]
    SUInit[SUInitialize]
    Load[SUModelCreateFromFileWithStatus]
    TexWriter[SUTextureWriterCreate]
    Entities[SUModelGetEntities]
    Layers[SUModelGetLayers]
  end
  subgraph geom [Geometry collection]
    ProcessEnt[process_entities]
    CollectImages[collect_placed_images]
    CollectLines[collect_line_segments]
  end
  subgraph gltf [glTF build]
    Materials[Materials + Textures + Images]
    Meshes[Per-layer meshes + ContourLines]
    Scene[Single scene, defaultScene 0]
    Write[WriteGltfSceneToFile GLB]
  end
  SKP --> SUInit --> Load --> TexWriter --> Entities --> Layers
  Entities --> ProcessEnt
  Entities --> CollectImages
  Entities --> CollectLines
  ProcessEnt --> Materials
  ProcessEnt --> Meshes
  CollectImages --> Materials
  CollectImages --> Meshes
  CollectLines --> Meshes
  Materials --> Scene
  Meshes --> Scene
  Scene --> Write
```

---

## 5. What IS converted

### 5.1 Entities (geometry)

- **Faces**  
  Every face from the root entities and from nested groups and component instances is processed. For each face:
  - **Material:** Both **front** and **back** materials are exported. Front material uses `SUFaceGetFrontMaterial` and front texture ID from `SUTextureWriterLoadFace`; back uses `SUFaceGetBackMaterial` and back texture ID. Back-face geometry is emitted as a separate chunk with the same positions, **negated normals**, and back UVs from `SUMeshHelperGetBackSTQCoords` (when the mesh has UVs).
  - **Layer:** The face’s layer is taken from `SUDrawingElementGetLayer` (after converting the face to a drawing element). If the entity lives inside a group or instance, that group/instance’s layer is used as the default for its children when the child does not override.
  - **Mesh data:** Triangulation and UVs come from `SUMeshHelperCreateWithTextureWriter` when the face has texture, otherwise `SUMeshHelperCreate`. Output: positions, normals, UVs (TEXCOORD_0), and triangle indices. Vertices, normals, and UVs are transformed by the combined group/instance transform; coordinates are converted from SketchUp internal units (inches) to meters (1 inch = 0.0254 m).

- **Groups**  
  Each group’s entities are processed recursively. The group’s transform is combined with the parent transform via `combine_transform(parent, SUGroupGetTransform)`. The group’s layer is used for child geometry that does not have its own layer.

- **Component instances**  
  Each instance’s **definition** entities are processed recursively. The instance transform is combined with the parent via `combine_transform(parent, SUComponentInstanceGetTransform)`. The instance’s layer is used for the definition’s geometry in the same way as for groups.

- **Curves**  
  For each curve (`SUEntitiesGetCurves`), all edges are obtained with `SUCurveGetEdges`. Each edge’s start and end vertex positions are read, transformed by the current combined transform, converted to meters, and appended as a line segment (six floats: x,y,z for start, x,y,z for end). This is done recursively through groups and instances.

- **Standalone edges**  
  `SUEntitiesGetNumEdges(entities, true, ...)` and `SUEntitiesGetEdges(..., true, ...)` return only **standalone** edges (edges not part of a face). Each such edge is exported as one line segment (start/end positions, transformed, inches→meters). Collection is recursive through groups and instances.

- **Placed images**  
  Image entities (`SUEntitiesGetNumImages` / `SUEntitiesGetImages`) are exported as textured quads. Each image’s transform and dimensions (`SUImageGetTransform`, `SUImageGetDimensions`) are applied; pixel data comes from `SUImageGetImageRep` and is converted to RGBA and embedded like face textures. One quad (two triangles) per image, with UVs (0,1)–(1,0). Collection is recursive through groups and instances; each placed image gets its own material and texture in the GLB.

### 5.2 Materials and textures

- **Front and back face**  
  Front material and texture are read as above; back face material and back texture ID from `SUTextureWriterLoadFace` are used for the back-face chunk. Back UVs come from `SUMeshHelperGetBackSTQCoords` when available.

- **Solid color**  
  If a face has no texture, the material is a solid color (RGBA from `SUMaterialGetColor`). Exported as `pbrMetallicRoughness.baseColorFactor` only (metallic 0, roughness 0.9).

- **Textured**  
  If a face has a texture, the material has `baseColorTexture` (texCoord 0) and `baseColorFactor` set to (1, 1, 1, 1). The texture image is obtained via `SUTextureWriterGetImageRep`, converted to 32-bit RGBA (alpha preserved), then encoded as PNG and embedded in the GLB. All textures share one sampler (LINEAR filtering, REPEAT wrap).

- **Alpha**  
  If the material color has alpha &lt; 255, or if the texture image has any non-opaque pixel, `alphaMode` is set to `"BLEND"`; otherwise it is left unset. All mesh materials have `doubleSided: true`.

- **Deduplication**  
  Materials are deduplicated by `MaterialKey` (texture_id, color_r, color_g, color_b, color_a). Order is determined by first occurrence. Geometry is bucketed by `LayerMaterialKey` (layer index + MaterialKey).

### 5.3 Layers

- Model layers come from `SUModelGetNumLayers` / `SUModelGetLayers`; names from `SULayerGetName`. If the model has no layers, a single name `"Default"` is used.

- **Mesh structure:** One glTF mesh is emitted per layer that has at least one face. Each such mesh has one primitive per (layer, material) chunk that has data. The corresponding node name is `"Layer: " + layer_name`. All layer nodes are direct children of the single scene (no hierarchy).

### 5.4 Line segments (contour / edges)

- All curve edges and standalone edges (with transforms applied recursively) are collected with **per-edge color** from `SUEdgeGetColor`. If the API call fails, a default (e.g. white) is used.

- They are exported as **one** additional mesh named `"ContourLines"` with **one primitive per unique color**: each primitive uses `MODE_LINE`, shared POSITION buffer, and a material whose `baseColorFactor` is that edge color (one material per distinct RGBA). The ContourLines node is a direct child of the scene, like the layer nodes.

### 5.5 Transforms

- The root has identity transform. Groups and instances apply their local transform; the combined transform is applied to vertices, normals, and line endpoints during collection. **No transform nodes** are written in the glTF: geometry is baked into world space per layer.

### 5.6 Units

- All linear dimensions: SketchUp internal units (inches) × 0.0254 → **meters** in the glTF.

### 5.7 glTF output shape (concrete)

- **Asset:** `version` "2.0", `generator` "drawdown-skp2glb".

- **Single buffer:** All vertex/index and line data in one binary blob.

- **One scene,** `defaultScene = 0`: list of nodes — one node per layer mesh, plus one for ContourLines if any line segments were collected.

- **Nodes:** Each node has a `mesh` index and `name`. No `matrix` or `translation` (geometry is already in world space).

- **Meshes:**  
  - Per-layer meshes: each has multiple primitives (one per material chunk). Each primitive has POSITION, NORMAL, TEXCOORD_0, indices, and material.  
  - ContourLines mesh: one primitive per unique line color, LINE mode, shared POSITION + per-color indices.

- **Materials:** One per unique MaterialKey (order preserved), including materials for placed-image textures (keyed by a reserved texture_id range). Then one material per unique line/edge color. PBR metallic-roughness only; textured materials reference baseColorTexture; alphaMode BLEND when applicable.

- **Textures / images:** One texture per unique texture ID from the texture writer, plus one per placed image entity; images embedded as PNG (`mimeType` image/png). Single shared sampler.

- **Write options:** `WriteGltfSceneToFile(&gltf, path, true, true, false, true)` — embed buffers, embed images, no pretty print, write binary (.glb).

---

## 6. What is NOT converted

The following are **not** read or written. This list is the reference for future work.

- **Guide points**  
  `SUEntitiesGetNumGuidePoints` / `SUEntitiesGetGuidePoints` are never called. Guide points do not appear in the GLB.

- **Guide lines**  
  `SUEntitiesGetNumGuideLines` / `SUEntitiesGetGuideLines` are never called. Guide lines do not appear.

- **Dimensions**  
  `SUEntitiesGetNumDimensions` and dimension entities are never read. No dimension geometry or text in the GLB.

- **Section planes**  
  `SUEntitiesGetNumSectionPlanes` is never called. Section plane state is not exported.

- **Texts**  
  `SUEntitiesGetNumTexts` is never called. 3D text entities are not exported.

- **Polyline3D**  
  `SUEntitiesGetNumPolyline3ds` is never called. Polyline3D entities are not exported (only curves and standalone edges contribute to lines).

- **Arc curves as separate geometry**  
  Arc curves are not treated as a distinct type; curves are traversed as edge lists only (same line export as other curves).

- **Layer folders**  
  Only the flat list from `SUModelGetLayers` is used. Layer folder hierarchy (if exposed by the API) is not represented.

- **Component / group names**  
  No glTF node or mesh names for individual groups or component instances; only `"Layer: <name>"` and `"ContourLines"`. Hierarchy is flattened to layers + one line mesh.

- **Scenes / pages**  
  SketchUp scenes (pages) are not read or exported. Single glTF scene only.

- **Styles**  
  Face styles and other style aspects are not exported. (Edge/line color is exported via `SUEdgeGetColor`; layer line style is not used as fallback.)

- **Environment**  
  Shadows, fog, sun, or other environment settings are not exported.

- **Metadata / extras**  
  No bounding box, LLA, or custom extras are written to the glTF.

- **Instanced rendering**  
  Each instance’s geometry is expanded into the layer buckets. No glTF instancing (e.g. KHR_mesh_quantization or EXT_mesh_gpu_instancing).

---

## 7. Key data structures and code map

All of the following are in [src/main.cpp](src/main.cpp).

| Item | Description | Approx. lines |
|------|-------------|---------------|
| **MaterialKey / LayerMaterialKey** | Define how materials are deduplicated and how geometry chunks are keyed (hash + equality). | 33–61 |
| **GeometryChunk** | positions, normals, uvs, indices, material_index. | 64–69 |
| **process_entities** | Entry for recursive face/group/instance traversal; calls `append_face_mesh` per face. | 221–288 |
| **append_face_mesh** | Mesh helper (with or without texture writer), front and back face chunks, layer+material bucketing, inch→meter, STQ→UV. | 116–285 |
| **collect_placed_images** | Image entities → quads (transform, dimensions, image rep→RGBA), recursive groups/instances. | 522–641 |
| **collect_line_segments** | Curves + standalone edges, per-edge color (SUEdgeGetColor), recursive groups/instances. | 363–458 |
| **extract_texture_image** | SUTextureWriter → SUImageRep → 32-bit RGBA, alpha preserved. | 461–519 |
| **extract_image_rep_to_rgba** | SUImageRep → 32-bit RGBA (for placed images). | 521–568 |
| **convert_skp_to_glb** | Full pipeline from SUInitialize through WriteGltfSceneToFile. | 644–end |

---

## 8. Configuration and limits

- **No config file or CLI flags**  
  All behaviour is fixed (e.g. units, doubleSided, whether to export lines). There is no way to toggle these from the command line.

- **Limits**  
  The code does not enforce explicit limits (e.g. max vertices or file size). Practical limits are imposed by the SDK, available memory, and tinygltf. Very large models may require more memory or future changes (e.g. chunking or streaming).

---

## 9. Where to change things (extension points)

- **Add an entity type**  
  In `process_entities`, add a block for the new entity; for images use `collect_placed_images`. If it contributes to lines, add corresponding handling in `collect_line_segments`. The SketchUp API header `model/entities.h` is the source for `SUEntitiesGetNum*` / `SUEntitiesGet*` APIs.

- **Export guide lines/points, dimensions, texts**  
  Add collection logic similar to curves/edges; decide glTF representation (e.g. lines, points, or custom mesh).

- **Layer hierarchy**  
  If the model or layer API exposes folders, reflect them in node hierarchy or node names.

- **Scenes**  
  Enumerate model scenes and export multiple glTF scenes or cameras.

- **CLI options**  
  Parse `argv` for flags (e.g. `--no-lines`, `--units=mm`) in `main()`; pass an options struct or extra parameters into `convert_skp_to_glb`.

- **Instancing**  
  Keep instance transforms and output one mesh per definition with one node per instance (with matrix). This would require a structural change from the current “bake per layer” approach.

---

## 10. Integration

The **backend** ([../backend/README.md](../backend/README.md)) invokes this executable when a user uploads a `.skp` file. Set the backend’s `CONVERTER_EXE` environment variable to the full path of `skp2glb.exe` if it is not at the default `../converter/build/Release/skp2glb.exe` relative to the backend directory.
