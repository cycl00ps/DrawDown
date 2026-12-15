import express from 'express';
import cors from 'cors';
import multer from 'multer';
import path from 'path';
import { fileURLToPath } from 'url';
import { spawn } from 'child_process';
import { createReadStream } from 'fs';
import fs from 'fs/promises';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const app = express();
const PORT = process.env.PORT || 3000;

// Converter executable (C++ build output). Set CONVERTER_EXE or use default path.
const CONVERTER_EXE = process.env.CONVERTER_EXE || path.join(__dirname, '..', 'converter', 'build', 'Release', 'skp2glb.exe');

app.use(cors());
app.use(express.json());

const upload = multer({
  dest: path.join(__dirname, 'tmp'),
  limits: { fileSize: 200 * 1024 * 1024 },
});

// Ensure tmp dir exists
await fs.mkdir(path.join(__dirname, 'tmp'), { recursive: true }).catch(() => {});

app.get('/', (req, res) => {
  res.type('text/plain').send(
    'DrawDown backend. Use the frontend at http://localhost:5173 to upload .skp files.\n' +
    'POST /api/convert with a .skp file to convert to GLB.'
  );
});

app.post('/api/convert', upload.single('file'), async (req, res) => {
  if (!req.file) {
    return res.status(400).send('No file uploaded');
  }
  const ext = path.extname(req.file.originalname || '').toLowerCase();
  if (ext !== '.skp') {
    await fs.unlink(req.file.path).catch(() => {});
    return res.status(400).send('Only .skp files are accepted');
  }

  const skpPath = req.file.path;
  const outPath = skpPath + '.glb';

  const tagsPath = skpPath + '.tags.json';
  let options;
  if (req.body.includeHiddenTags !== undefined) {
    try {
      options = JSON.parse(req.body.includeHiddenTags);
      if (!Array.isArray(options) || options.some(tag => typeof tag !== 'string')) {
        throw new Error('Expected tag names');
      }
    } catch {
      await fs.unlink(skpPath).catch(() => {});
      return res.status(400).send('includeHiddenTags must be a JSON array of tag names');
    }
  }

  try {
    const converterExists = await fs.access(CONVERTER_EXE).then(() => true).catch(() => false);
    if (!converterExists) {
      await fs.unlink(skpPath).catch(() => {});
      return res.status(503).send(
        'SKP converter not built. Build the converter project in /converter (see converter/README.md) and set CONVERTER_EXE if needed.'
      );
    }

    const args = [skpPath, outPath];
    if (options?.length) {
      await fs.writeFile(tagsPath, JSON.stringify(options));
      args.push(tagsPath);
    }

    await new Promise((resolve, reject) => {
      const proc = spawn(CONVERTER_EXE, args, {
        stdio: ['ignore', 'pipe', 'pipe'],
      });
      let stderr = '';
      proc.stderr?.on('data', (d) => { stderr += d.toString(); });
      proc.on('close', (code) => {
        if (code === 0) resolve();
        else reject(new Error(stderr || `Converter exited with code ${code}`));
      });
      proc.on('error', reject);
    });

    if (options?.length) await fs.unlink(tagsPath).catch(() => {});
    const stat = await fs.stat(outPath);
    if (stat.size === 0) {
      await fs.unlink(outPath).catch(() => {});
      await fs.unlink(skpPath).catch(() => {});
      return res.status(500).send('Converter produced empty file');
    }

    res.setHeader('Content-Type', 'model/gltf-binary');
    res.setHeader('Content-Length', stat.size);
    const stream = createReadStream(outPath);
    const cleanup = async () => {
      await fs.unlink(skpPath).catch(() => {});
      await fs.unlink(outPath).catch(() => {});
    };
    stream.once('close', cleanup);
    stream.once('error', error => res.destroy(error));
    res.once('close', () => stream.destroy());
    stream.pipe(res);
  } catch (err) {
    await fs.unlink(tagsPath).catch(() => {});
    await fs.unlink(skpPath).catch(() => {});
    await fs.unlink(outPath).catch(() => {});
    res.status(500).send(err.message || 'Conversion failed');
  }
});

app.listen(PORT, () => {
  console.log(`DrawDown backend on http://localhost:${PORT}`);
  console.log(`Converter exe: ${CONVERTER_EXE}`);
});
