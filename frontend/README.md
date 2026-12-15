# DrawDown frontend – 3D viewer

Single-page web viewer for glTF/GLB models (and SketchUp .skp via backend conversion). Navigate with WASD + mouse; optional layers, edges, and contours. This doc is scoped to the **frontend only**. For the full project (backend, converter), see the [root README](../README.md).

---

## Inspecting SketchUp models

Use **Saved view** to apply the saved camera, visibility, style, section settings,
and sun direction. **Restore** resets the selected saved view after navigating.
Use **Far** to adjust the camera draw distance in metres. Selecting or restoring
a saved view reapplies its camera clipping settings.
Change **Site time** to study sunlight, using the displayed UTC offset and
daylight-saving checkbox for the selected date.

The Tags and Model objects panels control visibility independently. An imported
SKP can be converted again with an additional hidden tag using its **Include**
button. **Section cuts**, **Annotations**, and **Guides** appear when the export
contains those features.

## 1. Install and run

- **Prerequisites:** Node.js LTS (e.g. 20.x). No backend or converter is required to run the app or to open **.glb** files.
- **Install:** From this folder run `npm install`.
- **Dev server:** `npm run dev` (or on Windows: `.\run-dev.ps1` after `Set-ExecutionPolicy Bypass -Scope Process` if scripts are disabled; or `run-dev.bat`).
- **URL:** http://localhost:5173 (Vite default).
- **Optional – .skp files:** To use "Open .skp file", the backend must be running on port 3000. Vite proxies `/api` to `http://localhost:3000` (see [vite.config.js](vite.config.js)). If the backend is down, the UI will show an error when converting.

---

## 2. What’s built

- **Single-page 3D viewer** for glTF/GLB models, with a SketchUp-like look (gradient sky/ground background, hemisphere + directional light, linear tone mapping, optional ground plane and edge/contour overlays).
- **Two ways to load:**  
  (1) **Open .glb (pre-converted)** – file picker, parse GLB client-side with GLTFLoader.  
  (2) **Open .skp file** – upload to backend `/api/convert`, receive GLB, then same parse path.
- **Top bar:** File buttons; **Light** and **Exposure** sliders; **Near** and **Far** (camera clipping planes) and **Speed** (movement speed) sliders; **Reset camera**; **Edges** and **Contours** checkboxes; status text.
- **Layers panel:** Appears when a model is loaded. Lists nodes whose name starts with `Layer: `; checkboxes toggle visibility (no backend dependency).
- **Controls:** Three.js FlyControls – WASD move, R/F up/down, mouse drag to look, Arrow keys pitch/yaw, Q/E roll. Speed is driven by the Speed slider only (no Shift modifier).

---

## 3. Customizations

Exact ranges, DOM ids, and behavior for each UI customization.

### Sliders (top bar)

| Control  | DOM id            | Range / default            | Behavior |
| -------- | ----------------- | -------------------------- | -------- |
| Light    | `light-slider`    | min 0, max 200, value 100  | `updateLightIntensity()`: percentage → scale for `dir.intensity`, `ambient.intensity`, `hemisphere.intensity` (e.g. dir = (pct/100)*1.2). |
| Exposure | `exposure-slider` | min 50, max 200, value 100  | `updateExposure()`: `renderer.toneMappingExposure = pct / 100`. |
| Near     | `near-slider`     | min 1, max 100, value 10    | `updateNearPlane()`: `camera.near = Math.max(0.001, val * 0.01)` then `camera.updateProjectionMatrix()`. Value 10 ≈ 0.1 (default); lower slider lets you get closer, and the near plane stays below the far plane. |
| Far      | `far-slider`      | Logarithmic range with a live readout in metres | Adjusts the camera far clipping plane. Saved views restore the imported distance. |
| Speed    | `speed-slider`    | min 5, max 200, value 100   | `getMovementSpeed()` reads `document.getElementById('speed-slider')` each frame (avoids stale ref). Returns `(pct / 100) * 4` so 100% = 4. No Shift modifier; speed is slider-only. |

### Toggles (top bar)

| Control  | DOM id            | Default   | Behavior |
| -------- | ----------------- | --------- | -------- |
| Edges    | `edges-toggle`    | unchecked | Per mesh: `THREE.EdgesGeometry(geometry, 15)` + `LineSegments` with `EDGES_MATERIAL` (color `0x111111`). Checkbox toggles visibility of all edge line objects in `edgeLines[]`. |
| Contours | `contours-toggle` | checked   | After load, nodes with `name === 'ContourLines'` are collected into `contourNodes[]`. Checkbox toggles their `visible` (e.g. terrain contour lines from converter). |

### Layers panel

- **Convention:** Any scene node whose `name` starts with `LAYER_PREFIX` (`'Layer: '`) is treated as a layer. Display name = `name.slice(LAYER_PREFIX.length)` or `'Layer'`.
- **UI:** Panel `#panels` with `#layers-list`; one checkbox per layer; toggling sets `node.visible`. Panel is shown when a model is loaded (`panelsEl.style.display = 'block'`).
- **Functions:** `collectLayerNodes(modelGroup, out)`, `buildLayersPanel()`; layer checkbox listener in [main.js](main.js).

### SketchUp-like look (environment and materials)

- **Background:** Canvas texture gradient (sky grey/blue top → light grey bottom), no fog (`scene.fog = null`).
- **Lighting:** HemisphereLight + DirectionalLight + AmbientLight; linear tone mapping (`THREE.LinearToneMapping`); directional casts shadows (PCFShadowMap, mapSize 2048, bias -0.0001).
- **Ground plane:** Added after load; size from model bounds (`maxHoriz * 2.5`); color `0xd0ddc8`; Y position below model; `receiveShadow = true`.
- **Materials on load:** DrawDown metadata enables native glTF PBR materials and imported shadow flags. Legacy imports retain the viewer's matte material defaults.

### Reset camera

- `resetCamera()`: Computes model bounds via `getModelBounds(modelGroup)`; positions camera at offset from center (e.g. `center + d*0.7` in X/Z, `center + d*0.5` in Y) and `camera.lookAt(center)`; `d = max(size.x, size.y, size.z) * 1.2`.

---

## 4. How it works (architecture)

**Files:**

- **[index.html](index.html)** – Single HTML page: top bar (`#ui`), layers panel (`#panels`), canvas (`#canvas`), hint, loading overlay. Inline CSS. Entry script: `/main.js`.
- **[main.js](main.js)** – All app logic: Three.js scene, camera, renderer, lights, controls; DOM refs; load/convert helpers; layer panel build; animate loop. No framework; vanilla JS modules.
- **[vite.config.js](vite.config.js)** – Vite config: port 5173, proxy `/api` → `http://localhost:3000`.

**Dependencies ([package.json](package.json)):** `three` (Three.js), `vite` (dev/build). Uses `GLTFLoader` and `FlyControls` from Three.js addons.

**Data flow:**

- **.glb path:** User selects file → `loadModelFromBlob(blob)` → `GLTFLoader.parse()` → add `gltf.scene` to scene as `modelGroup` → center/scale, ground plane, edges, contours, layers panel, reset camera.
- **.skp path:** User selects file → `convertAndLoadSkp(file)` → `POST /api/convert` with FormData → response blob → same `loadModelFromBlob(blob)`.
- **Animation:** Each frame: `getMovementSpeed()` from Speed slider → `controls.movementSpeed` → `controls.update(delta)` → `renderer.render()`.

**Important globals and functions in main.js:**

- **Scene/camera/renderer:** Created once at load. Camera near plane updated by `updateNearPlane()` from Near slider.
- **Lights:** `dir` (directional), `ambient`, `hemisphere`; intensity tuned by `updateLightIntensity()` from Light slider. Exposure from Exposure slider via `updateExposure()`.
- **Controls:** `FlyControls(camera, canvas)`; `controls.rollSpeed = 0.4`, `controls.dragToLook = true`.
- **Layer convention:** Any scene node whose `name` starts with `LAYER_PREFIX` (`'Layer: '`) is listed in the layers panel; toggling the checkbox sets `node.visible`.
- **Edges/contours:** After load, meshes get an `EdgesGeometry` overlay (visibility tied to Edges checkbox). Nodes named `ContourLines` are collected and toggled by the Contours checkbox.
- **Ground plane:** Added after load; size from model bounds; color `0xd0ddc8`; receives shadows.

---

## 5. Where to change things (maintainer guide)

| Goal | Where |
|------|--------|
| Add a top-bar control | [index.html](index.html) – add element in `#ui`; [main.js](main.js) – ref, listener, and any update logic (e.g. slider → existing pattern like Light/Near/Speed). |
| Change movement or look behavior | [main.js](main.js) – FlyControls config and animate loop; speed comes from `getMovementSpeed()`. |
| Change lighting or exposure | [main.js](main.js) – light creation, `updateLightIntensity()`, `updateExposure()`, and renderer tone mapping. |
| Change camera near/far or projection | [main.js](main.js) – camera creation and `updateNearPlane()`. |
| Change how the model is displayed (materials, shadows, transparency) | [main.js](main.js) – inside `loadModelFromBlob` in the `loader.parse` success callback (mesh traverse: materials, castShadow/receiveShadow, renderOrder, edges). |
| Change layer list or visibility | [main.js](main.js) – `LAYER_PREFIX`, `collectLayerNodes`, `buildLayersPanel`, and the layers checkbox listener. |
| Change API endpoint for .skp | [main.js](main.js) – `convertAndLoadSkp`: `fetch('/api/convert', ...)`. Backend must serve that route. |
| Change dev port or API proxy | [vite.config.js](vite.config.js) – `server.port`, `server.proxy`. |

---

## 6. Build and preview

- **Production build:** `npm run build` (output in `dist/`). No proxy in production; `/api` must be served by your own backend or the built app will only support .glb.
- **Preview build locally:** `npm run preview` (serves `dist/`).
