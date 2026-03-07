import * as THREE from 'three';
import { GLTFLoader } from 'three/addons/loaders/GLTFLoader.js';
import { FlyControls } from 'three/addons/controls/FlyControls.js';

const canvas = document.getElementById('canvas');
const statusEl = document.getElementById('status');
const loadingEl = document.getElementById('loading');
const resetBtn = document.getElementById('reset-cam');
const fileSkp = document.getElementById('file-skp');
const fileGlb = document.getElementById('file-glb');
const panelsEl = document.getElementById('panels');
const layersListEl = document.getElementById('layers-list');
const lightSliderEl = document.getElementById('light-slider');
const exposureSliderEl = document.getElementById('exposure-slider');
const edgesToggleEl = document.getElementById('edges-toggle');
const contoursToggleEl = document.getElementById('contours-toggle');
const nearSliderEl = document.getElementById('near-slider');
const speedSliderEl = document.getElementById('speed-slider');
const skyTintSliderEl = document.getElementById('sky-tint-slider');
const ambientTintSliderEl = document.getElementById('ambient-tint-slider');

// Scene
const scene = new THREE.Scene();
// SketchUp-like gradient background (sky at top, ground at bottom)
const bgCanvas = document.createElement('canvas');
bgCanvas.width = 2;
bgCanvas.height = 256;
const bgCtx = bgCanvas.getContext('2d');
const bgGrad = bgCtx.createLinearGradient(0, 0, 0, 256);
bgGrad.addColorStop(0, '#e0e4e8');
bgGrad.addColorStop(0.6, '#e8e8e8');
bgGrad.addColorStop(1, '#e8ece4');
bgCtx.fillStyle = bgGrad;
bgCtx.fillRect(0, 0, 2, 256);
const bgTexture = new THREE.CanvasTexture(bgCanvas);
bgTexture.magFilter = THREE.LinearFilter;
bgTexture.minFilter = THREE.LinearFilter;
scene.background = bgTexture;
// Fog disabled for SketchUp look parity (was flattening depth)
scene.fog = null;

const camera = new THREE.PerspectiveCamera(60, window.innerWidth / window.innerHeight, 0.1, 2000);
camera.position.set(10, 5, 10);

const renderer = new THREE.WebGLRenderer({ canvas, antialias: true });
renderer.setSize(window.innerWidth, window.innerHeight);
renderer.setPixelRatio(Math.min(window.devicePixelRatio, 2));
renderer.outputColorSpace = THREE.SRGBColorSpace;
// Linear tone mapping for SketchUp-like flatter look
renderer.toneMapping = THREE.LinearToneMapping;
renderer.toneMappingExposure = 1;
renderer.shadowMap.enabled = true;
renderer.shadowMap.type = THREE.PCFSoftShadowMap;

// Lights – SketchUp-like: hemisphere (sky/ground) + softer directional
const ambient = new THREE.AmbientLight(0x404060, 0.5);
scene.add(ambient);
const hemisphere = new THREE.HemisphereLight(0x87ceeb, 0x6a6a6a, 0.65);
scene.add(hemisphere);
const dir = new THREE.DirectionalLight(0xffffff, 0.9);
dir.position.set(20, 40, 20);
dir.target.position.set(0, 0, 0);
dir.castShadow = true;
dir.shadow.mapSize.width = 2048;
dir.shadow.mapSize.height = 2048;
dir.shadow.camera.near = 0.5;
dir.shadow.camera.far = 400;
dir.shadow.camera.left = -80;
dir.shadow.camera.right = 80;
dir.shadow.camera.top = 80;
dir.shadow.camera.bottom = -80;
dir.shadow.bias = -0.0001;
scene.add(dir);
scene.add(dir.target);

const LAYER_PREFIX = 'Layer: ';

function lerpHex(hexCool, hexWarm, t) {
  const r0 = (hexCool >> 16) & 0xff, g0 = (hexCool >> 8) & 0xff, b0 = hexCool & 0xff;
  const r1 = (hexWarm >> 16) & 0xff, g1 = (hexWarm >> 8) & 0xff, b1 = hexWarm & 0xff;
  const r = Math.round(r0 + (r1 - r0) * t);
  const g = Math.round(g0 + (g1 - g0) * t);
  const b = Math.round(b0 + (b1 - b0) * t);
  return (r << 16) | (g << 8) | b;
}

function updateSkyTint() {
  const value = parseInt(skyTintSliderEl?.value, 10) ?? 0;
  const t = Math.max(0, Math.min(1, value / 100));
  const lerpedHex = lerpHex(0x87ceeb, 0xc8d4e0, t);
  hemisphere.color.setHex(lerpedHex);
}

function updateAmbientTint() {
  const value = parseInt(ambientTintSliderEl?.value, 10) ?? 0;
  const t = Math.max(0, Math.min(1, value / 100));
  const lerpedHex = lerpHex(0x404060, 0x505050, t);
  ambient.color.setHex(lerpedHex);
}

function updateLightIntensity() {
  const pct = parseInt(lightSliderEl.value, 10) || 100;
  const t = pct / 100;
  dir.intensity = t * 1.2;
  ambient.intensity = 0.3 + 0.4 * t;
  if (hemisphere) hemisphere.intensity = 0.4 + 0.4 * t;
}

function updateExposure() {
  const pct = parseInt(exposureSliderEl?.value, 10) || 100;
  renderer.toneMappingExposure = pct / 100;
}

function updateNearPlane() {
  const val = parseInt(nearSliderEl?.value, 10) ?? 10;
  const near = Math.max(0.001, val * 0.01);
  camera.near = near;
  camera.updateProjectionMatrix();
}

function getMovementSpeed() {
  const el = document.getElementById('speed-slider');
  const pct = parseInt(el?.value, 10) || 100;
  return (pct / 100) * 4;
}

let layerNodes = [];

function collectLayerNodes(obj, out) {
  if (!obj) return;
  if (typeof obj.name === 'string' && obj.name.startsWith(LAYER_PREFIX)) {
    out.push(obj);
  }
  if (obj.children && obj.children.length) {
    for (let i = 0; i < obj.children.length; i++)
      collectLayerNodes(obj.children[i], out);
  }
}

function buildLayersPanel() {
  layersListEl.innerHTML = '';
  layerNodes = [];
  if (!modelGroup) return;
  const nodes = [];
  collectLayerNodes(modelGroup, nodes);
  nodes.forEach((child) => {
    const layerName = child.name.slice(LAYER_PREFIX.length) || 'Layer';
    layerNodes.push({ name: layerName, node: child });
    const li = document.createElement('li');
    const cb = document.createElement('input');
    cb.type = 'checkbox';
    cb.checked = child.visible;
    cb.addEventListener('change', () => {
      child.visible = cb.checked;
      modelGroup.updateMatrixWorld(true);
    });
    li.appendChild(cb);
    li.appendChild(document.createTextNode(layerName));
    li.addEventListener('click', (e) => {
      if (e.target !== cb) {
        cb.checked = !cb.checked;
        child.visible = cb.checked;
        modelGroup.updateMatrixWorld(true);
      }
    });
    layersListEl.appendChild(li);
  });
  if (nodes.length === 0) {
    const li = document.createElement('li');
    li.className = 'layers-empty';
    li.textContent = 'No layers in this model';
    layersListEl.appendChild(li);
  }
  panelsEl.style.display = 'block';
}

// FlyControls: WASD move, R/F up/down, drag to look, Arrows pitch/yaw, Q/E roll
const controls = new FlyControls(camera, canvas);
controls.rollSpeed = 0.4;
controls.dragToLook = true;

let modelGroup = null;
let groundPlane = null;
let edgeLines = [];
let contourNodes = [];
const EDGES_MATERIAL = new THREE.LineBasicMaterial({ color: 0x111111 });
let bbox = new THREE.Box3();
let bboxCenter = new THREE.Vector3();
let bboxSize = new THREE.Vector3();

function setStatus(msg) {
  statusEl.textContent = msg;
}

function setLoading(show) {
  loadingEl.classList.toggle('show', show);
}

function disposeModel() {
  edgeLines.forEach((line) => {
    if (line.geometry) line.geometry.dispose();
  });
  edgeLines = [];
  contourNodes = [];
  if (groundPlane) {
    scene.remove(groundPlane);
    groundPlane.geometry.dispose();
    groundPlane.material.dispose();
    groundPlane = null;
  }
  if (modelGroup) {
    scene.remove(modelGroup);
    modelGroup.traverse((o) => {
      if (o.geometry) o.geometry.dispose();
      if (o.material) {
        if (Array.isArray(o.material)) o.material.forEach((m) => m.dispose());
        else o.material.dispose();
      }
    });
    modelGroup = null;
  }
}

function getModelBounds(group) {
  bbox.makeEmpty();
  group.traverse((obj) => {
    if (obj.isMesh && obj.geometry) {
      obj.geometry.computeBoundingBox();
      bbox.union(obj.geometry.boundingBox.clone().applyMatrix4(obj.matrixWorld));
    }
  });
  bbox.getCenter(bboxCenter);
  bbox.getSize(bboxSize);
  return { center: bboxCenter.clone(), size: bboxSize.clone() };
}

function centerAndScaleModel(group) {
  const { center, size } = getModelBounds(group);
  const maxDim = Math.max(size.x, size.y, size.z);
  const scale = maxDim > 0 ? 50 / maxDim : 1;
  group.position.sub(center);
  group.scale.multiplyScalar(scale);
  group.updateMatrixWorld(true);
  return getModelBounds(group);
}

function resetCamera() {
  if (!modelGroup) return;
  const { center, size } = getModelBounds(modelGroup);
  const d = Math.max(size.x, size.y, size.z) * 1.2;
  camera.position.set(center.x + d * 0.7, center.y + d * 0.5, center.z + d * 0.7);
  camera.lookAt(center);
}

function loadModelFromBlob(blob) {
  setLoading(true);
  setStatus('Loading model…');
  const loader = new GLTFLoader();
  blob
    .arrayBuffer()
    .then((buf) => {
      loader.parse(
        buf,
        '',
        (gltf) => {
          if (!gltf.asset) gltf.asset = { version: '2.0' };
          disposeModel();
          modelGroup = gltf.scene;
          scene.add(modelGroup);
          modelGroup.updateMatrixWorld(true);
          modelGroup.traverse((obj) => {
            if (obj.isMesh) {
              obj.castShadow = true;
              obj.receiveShadow = true;
              const mats = Array.isArray(obj.material) ? obj.material : [obj.material];
              let hasTransparent = false;
              mats.forEach((m) => {
                if (!m) return;
                if (m.roughness !== undefined) m.roughness = 1;
                if (m.metalness !== undefined) m.metalness = 0;
                if (m.transparent || (m.opacity !== undefined && m.opacity < 1)) {
                  m.transparent = true;
                  m.depthWrite = false;
                  hasTransparent = true;
                }
              });
              if (hasTransparent) obj.renderOrder = 1;
              if (obj.geometry) {
                const edgeGeom = new THREE.EdgesGeometry(obj.geometry, 15);
                const edgeLine = new THREE.LineSegments(edgeGeom, EDGES_MATERIAL);
                edgeLine.visible = !!edgesToggleEl?.checked;
                obj.add(edgeLine);
                edgeLines.push(edgeLine);
              }
            }
          });
          centerAndScaleModel(modelGroup);
          contourNodes = [];
          modelGroup.traverse((obj) => {
            if (obj.name === 'ContourLines') contourNodes.push(obj);
          });
          if (contoursToggleEl) {
            const on = !!contoursToggleEl.checked;
            contourNodes.forEach((n) => { n.visible = on; });
          }
          const { center, size } = getModelBounds(modelGroup);
          const maxHoriz = Math.max(size.x, size.z, 1);
          const groundGeom = new THREE.PlaneGeometry(maxHoriz * 2.5, maxHoriz * 2.5);
          const groundMat = new THREE.MeshStandardMaterial({ color: 0xe8e8e0, roughness: 1, metalness: 0 });
          groundPlane = new THREE.Mesh(groundGeom, groundMat);
          groundPlane.rotation.x = -Math.PI / 2;
          groundPlane.position.set(0, center.y - size.y / 2 - 0.01, 0);
          groundPlane.receiveShadow = true;
          scene.add(groundPlane);
          resetCamera();
          buildLayersPanel();
          setStatus('Model loaded. WASD move · R/F up/down · Drag to look · Arrows · Q/E roll');
          setLoading(false);
        },
        (err) => {
          setStatus('Failed to load: ' + (err.message || 'Unknown error'));
          setLoading(false);
        }
      );
    })
    .catch((err) => {
      setStatus('Failed to load: ' + (err.message || 'Unknown error'));
      setLoading(false);
    });
}

async function convertAndLoadSkp(file) {
  setLoading(true);
  setStatus('Converting .skp…');
  const form = new FormData();
  form.append('file', file);
  try {
    const res = await fetch('/api/convert', {
      method: 'POST',
      body: form,
    });
    if (!res.ok) {
      const text = await res.text();
      throw new Error(text || res.statusText);
    }
    const blob = await res.blob();
    loadModelFromBlob(blob);
  } catch (e) {
    setStatus('Convert failed: ' + (e.message || 'Server not available'));
    setLoading(false);
  }
}

resetBtn.addEventListener('click', resetCamera);

fileSkp.addEventListener('change', (e) => {
  const file = e.target.files?.[0];
  if (file) convertAndLoadSkp(file);
  e.target.value = '';
});

fileGlb.addEventListener('change', (e) => {
  const file = e.target.files?.[0];
  if (file) loadModelFromBlob(file);
  e.target.value = '';
});

lightSliderEl.addEventListener('input', updateLightIntensity);
lightSliderEl.addEventListener('change', updateLightIntensity);
if (exposureSliderEl) {
  exposureSliderEl.addEventListener('input', updateExposure);
  exposureSliderEl.addEventListener('change', updateExposure);
}
if (nearSliderEl) {
  nearSliderEl.addEventListener('input', updateNearPlane);
  nearSliderEl.addEventListener('change', updateNearPlane);
}
if (skyTintSliderEl) {
  skyTintSliderEl.addEventListener('input', updateSkyTint);
  skyTintSliderEl.addEventListener('change', updateSkyTint);
}
if (ambientTintSliderEl) {
  ambientTintSliderEl.addEventListener('input', updateAmbientTint);
  ambientTintSliderEl.addEventListener('change', updateAmbientTint);
}
if (edgesToggleEl) {
  edgesToggleEl.addEventListener('change', () => {
    const on = !!edgesToggleEl.checked;
    edgeLines.forEach((line) => { line.visible = on; });
  });
}
if (contoursToggleEl) {
  contoursToggleEl.addEventListener('change', () => {
    const on = !!contoursToggleEl.checked;
    contourNodes.forEach((n) => { n.visible = on; });
  });
}
updateLightIntensity();
updateExposure();
updateNearPlane();
updateSkyTint();
updateAmbientTint();

// Resize
window.addEventListener('resize', () => {
  camera.aspect = window.innerWidth / window.innerHeight;
  camera.updateProjectionMatrix();
  renderer.setSize(window.innerWidth, window.innerHeight);
});

const clock = new THREE.Clock();
function animate() {
  const delta = clock.getDelta();
  controls.movementSpeed = getMovementSpeed();
  controls.update(delta);
  renderer.render(scene, camera);
  requestAnimationFrame(animate);
}
animate();
