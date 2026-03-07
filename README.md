# DrawDown – SketchUp-style web viewer

Open and view SketchUp (`.skp`) files in the browser. Navigate with **WASD** + mouse (look and zoom), with **Fly** and **Walk** modes (toggle with **F**).

## Quick start

### 1. Install dependencies

- **Node.js** (LTS, e.g. 20.x) – for frontend and backend.
- **Trimble SketchUp Desktop SDK** (Windows) – only needed to build the SKP→GLB converter.  
  Download: [developer.trimble.com/docs/sketchup/tools/sdk/](https://developer.trimble.com/docs/sketchup/tools/sdk/)

### 2. Frontend (viewer)

**Windows – PowerShell (recommended):**  
Allow scripts for this window only (reverts when you close it), then run:
```powershell
Set-ExecutionPolicy -ExecutionPolicy Bypass -Scope Process
cd frontend
.\run-dev.ps1
```

**Windows – CMD:** `cd frontend` then `run-dev.bat`

Or run the steps yourself (use `;` not `&&` in PowerShell):
```powershell
cd frontend
npm install; npm run dev
```

Open http://localhost:5173. You can open a pre-converted **.glb** file via “Open .glb (pre-converted)” to try the viewer before the converter is built.

**If `npm` is not recognized:** Install Node.js LTS from https://nodejs.org/, then close and reopen PowerShell. The script `run-dev.ps1` also looks for Node in `Program Files\nodejs` and `%LOCALAPPDATA%\Programs\node` if it's not in PATH.

### 3. Backend (optional until converter is built)

**PowerShell:** `cd backend` then `.\run.ps1`  
Or: `npm install; npm start`

Runs on http://localhost:3000. The frontend (Vite) proxies `/api` to this server. Without the converter built, “Open .skp file” will show a message that the converter is not available.

### 4. Build the SKP → GLB converter (Windows)

Requires **Visual Studio 2022** with “Desktop development with C++” and the **SketchUp Desktop SDK**.

1. Set `SKETCHUP_SDK_ROOT` to the SDK root (e.g. the folder that contains `headers`, `lib`, `bin`).
2. Build:

```bash
cd converter
mkdir build
cd build
cmake .. -DSKETCHUP_SDK_ROOT="C:/Path/To/SketchUpSDK"
cmake --build . --config Release
```

3. Either:
   - Copy `SketchUpAPI.dll` and `SketchUpCommonPreferences.dll` from the SDK `bin/x64` into `converter/build/Release/`, or
   - Run the backend with the converter in `PATH` and set `CONVERTER_EXE` to the full path of `skp2glb.exe`.

Example (PowerShell):

```powershell
$env:CONVERTER_EXE = "G:\Projects\DrawDown\converter\build\Release\skp2glb.exe"
cd backend; node server.js
```

## Project layout

| Folder       | Purpose |
|-------------|---------|
| `frontend/` | Web viewer (Vite + Three.js). Upload .skp or .glb, fly/walk navigation. |
| `backend/`  | Node server. Receives .skp uploads, calls converter, returns GLB. |
| `converter/`| C++ tool using SketchUp C API: reads .skp, writes .glb. |

## Controls

- **WASD** – Move
- **Mouse** – Look
- **Scroll** – Zoom
- **F** – Toggle Fly / Walk mode
- **Reset camera** – Frame the model

