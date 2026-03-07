# DrawDown backend

Express server that accepts .skp file uploads and returns GLB by spawning the external C++ converter (skp2glb). The frontend proxies `/api` to this server. This doc is scoped to the **backend only**. For the full project (frontend, converter build), see the [root README](../README.md).

---

## 1. Install and run

- **Prerequisites:** Node.js LTS (e.g. 20.x). The **converter** (skp2glb.exe) is optional to run the server; without it, `POST /api/convert` returns 503.
- **Install:** From this folder run `npm install`.
- **Run:** `npm start` (or `npm run dev`; both run `node server.js`). On Windows, `.\run.ps1` if available.
- **URL:** http://localhost:3000 (or `process.env.PORT`). The frontend (Vite) proxies `/api` to this server.
- **Converter:** To actually convert .skp files, the C++ converter must be built (see root or converter README). Set `CONVERTER_EXE` to the full path of `skp2glb.exe` if it is not at the default `../converter/build/Release/skp2glb.exe`.

---

## 2. What's built

- **Express server** that accepts .skp file uploads and returns GLB by spawning the external converter (skp2glb.exe).
- **Routes:** `GET /` – plain-text info message. `POST /api/convert` – multipart form with a single file field `file`; accepts only .skp; returns GLB binary or an error.
- **No database or auth.** Uploaded files and converter output are written to a `tmp` directory and deleted after the response (or on error).
- **CORS** enabled so the frontend (different origin) can call the API.

---

## 3. Configuration and API

Exact env vars, limits, and response behavior.

### Environment variables

| Variable        | Default                                      | Purpose                                                                                       |
| --------------- | --------------------------------------------- | --------------------------------------------------------------------------------------------- |
| `PORT`          | 3000                                          | HTTP server listen port.                                                                      |
| `CONVERTER_EXE` | `../converter/build/Release/skp2glb.exe` (relative to backend dir) | Full path to the skp2glb executable. Checked before each conversion; if missing, respond 503. |

### Multer (upload)

- **Field name:** `file` (frontend must use this in FormData).
- **Destination:** `tmp/` inside the backend folder (created at startup if needed).
- **Limit:** 200 MB (`fileSize: 200 * 1024 * 1024`). Larger uploads are rejected by multer.

### Routes

| Method + path       | Request                              | Success                                                                                       | Errors                                                                                                                                                      |
| ------------------- | ------------------------------------ | --------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `GET /`             | -                                    | 200, `text/plain`: short message directing user to frontend and describing POST /api/convert. | -                                                                                                                                                           |
| `POST /api/convert`| `multipart/form-data`, field `file` = .skp file | 200, `Content-Type: model/gltf-binary`, body = GLB bytes (streamed). Temp .skp and .glb files deleted after send. | 400 no file or not .skp (temp file deleted); 503 converter exe not found (temp file deleted); 500 converter non-zero exit or empty output (temp files deleted), body = error message. |

### Converter invocation

- **Call:** `spawn(CONVERTER_EXE, [skpPath, outPath], { stdio: ['ignore', 'pipe', 'pipe'] })`. stderr is captured and sent to the client on non-zero exit.
- **Temp paths:** Upload → `tmp/<multer filename>`; output → same path + `.glb`.

---

## 4. How it works (architecture)

**Files:**

- **[server.js](server.js)** – Single entry: Express app, CORS, multer config, tmp dir creation, GET `/`, POST `/api/convert` handler, `app.listen(PORT)`. No separate route files.
- **[package.json](package.json)** – Scripts: `start` and `dev` both run `node server.js`. Dependencies: `express`, `multer`, `cors`.

**Data flow:**

1. Client sends `POST /api/convert` with multipart body.
2. Multer writes the file to `tmp/` and sets `req.file`.
3. Server checks `.skp` extension (400 if not) and that `CONVERTER_EXE` exists (503 if not).
4. Server spawns converter with `[skpPath, outPath]`; on non-zero exit, rejects with stderr and responds 500.
5. If the output .glb has size 0, respond 500 and delete temp files.
6. On success: set `Content-Type: model/gltf-binary`, `Content-Length`, stream the .glb; on stream `end` or `error`, unlink both temp files.
7. On any error (400, 503, 500), handler unlinks `skpPath` and `outPath` where applicable.

**Important behavior in server.js:**

- **Converter check:** Before spawning, `fs.access(CONVERTER_EXE)`; if it fails, respond 503 and unlink the uploaded file.
- **Cleanup:** On success, temp files are removed in the stream `end`/`error` callbacks. On any error (400, 503, 500), the handler unlinks both `skpPath` and `outPath` (if present) where applicable.
- **Empty output:** If the .glb file exists but has size 0, respond 500 and delete both temp files.
- **Response headers:** On 200, `Content-Type: model/gltf-binary` and `Content-Length: stat.size`.

---

## 5. Where to change things (maintainer guide)

| Goal | Where |
|------|--------|
| Change port or converter path | [server.js](server.js) – `PORT`, `CONVERTER_EXE` (or rely on env). |
| Change upload limit or field name | [server.js](server.js) – `multer({ limits, ... })` and `upload.single('file')`; frontend must use same field name. |
| Change tmp directory | [server.js](server.js) – `multer.dest` and `fs.mkdir` path. |
| Add a new route (e.g. health, metadata) | [server.js](server.js) – add `app.get`/`app.post` before `app.listen`. |
| Change error messages or status codes | [server.js](server.js) – inside the `/api/convert` handler (400, 503, 500 branches). |
| Change how the converter is invoked (args, env) | [server.js](server.js) – `spawn(CONVERTER_EXE, [skpPath, outPath], { ... })`; add `env` or different args if the converter API changes. |
| Add middleware (e.g. logging, rate limit) | [server.js](server.js) – `app.use(...)` after CORS and express.json. |
