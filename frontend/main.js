import * as THREE from 'three';
import { sectionGeometry } from './section-geometry.js';
import { solarDirection } from './solar.js';
import { RoomEnvironment } from 'three/addons/environments/RoomEnvironment.js';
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
const farSliderEl = document.getElementById('far-slider');
const farDistanceEl = document.getElementById('far-distance');
const defaultFar = 2000;
const minFarMetres = 0.01;
let maxFarMetres = defaultFar;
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

let camera = new THREE.PerspectiveCamera(60, window.innerWidth / window.innerHeight, 0.1, defaultFar);
camera.position.set(10, 5, 10);

const renderer = new THREE.WebGLRenderer({ canvas, antialias: true });
renderer.setSize(window.innerWidth, window.innerHeight);
renderer.setPixelRatio(Math.min(window.devicePixelRatio, 2));
renderer.outputColorSpace = THREE.SRGBColorSpace;
// Linear tone mapping for SketchUp-like flatter look
renderer.toneMapping = THREE.LinearToneMapping;
renderer.toneMappingExposure = 1;
renderer.shadowMap.enabled = true;
renderer.shadowMap.autoUpdate = false;
renderer.localClippingEnabled = true;
renderer.shadowMap.type = THREE.PCFShadowMap;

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

let pendingFrame;
let previousFrameTime;
let dirty = false;
let contextLost = false;

function scheduleFrame() {
  if (pendingFrame === undefined && !document.hidden && !contextLost)
    pendingFrame = requestAnimationFrame(drawFrame);
}

function requestRender(shadows = false) {
  dirty = true;
  if (shadows) renderer.shadowMap.needsUpdate = true;
  scheduleFrame();
}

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
  requestRender();
}

function updateAmbientTint() {
  const value = parseInt(ambientTintSliderEl?.value, 10) ?? 0;
  const t = Math.max(0, Math.min(1, value / 100));
  const lerpedHex = lerpHex(0x404060, 0x505050, t);
  ambient.color.setHex(lerpedHex);
  requestRender();
}

function updateLightIntensity() {
  const pct = Number(lightSliderEl.value);
  const t = pct / 100;
  const direct = Number.isFinite(solarView?.Light) ? solarView.Light / 100 : 1;
  const fill = Number.isFinite(solarView?.Dark) ? 1 - solarView.Dark / 100 : 1;
  dir.intensity = t * 1.2 * direct;
  ambient.intensity = (0.3 + 0.4 * t) * fill;
  hemisphere.intensity = (0.4 + 0.4 * t) * fill;
  requestRender();
}

function updateExposure() {
  const pct = parseInt(exposureSliderEl?.value, 10) || 100;
  renderer.toneMappingExposure = pct / 100;
  requestRender();
}

function updateNearPlane() {
  const val = parseInt(nearSliderEl?.value, 10) ?? 10;
  const near = Math.max(0.001, val * 0.01);
  camera.near = Math.min(near, camera.far / 1.01);
  camera.updateProjectionMatrix();
  requestRender();
}

function syncFarSlider() {
  const distance = camera.far / (modelGroup?.scale.y ?? 1);
  maxFarMetres = Math.max(maxFarMetres, distance);
  const fraction = Math.log(distance / minFarMetres) / Math.log(maxFarMetres / minFarMetres);
  farSliderEl.value = fraction * Number(farSliderEl.max);
  const label = `${Number(distance.toPrecision(4))} m`;
  farDistanceEl.value = label;
  farSliderEl.setAttribute('aria-valuetext', label);
}

farSliderEl.addEventListener('input', () => {
  const fraction = farSliderEl.valueAsNumber / Number(farSliderEl.max);
  const distance = minFarMetres * (maxFarMetres / minFarMetres) ** fraction;
  camera.far = Math.max(camera.near * 1.01, distance * (modelGroup?.scale.y ?? 1));
  camera.updateProjectionMatrix();
  syncFarSlider();
  requestRender();
});

function getMovementSpeed() {
  const el = document.getElementById('speed-slider');
  const pct = parseInt(el?.value, 10) || 100;
  return (pct / 100) * 4;
}

let layerNodes = [];

let sourceNodeNames = new WeakMap();
let tagFolders;
const scenePicker = document.getElementById('saved-view');
let savedViews = [];

const solarControls = document.getElementById('solar-controls');
const siteTime = document.getElementById('site-time');
const siteOffset = document.getElementById('site-offset');
const siteDst = document.getElementById('site-dst');
const siteShadows = document.getElementById('site-shadows');
let solarView;
let sourceYUp = false;
const sourceRotation = new THREE.Matrix4().makeRotationX(-Math.PI / 2);
const sourceToWorld = new THREE.Matrix4();

function sourcePoint(point) {
  const vector = new THREE.Vector3(...point);
  return sourceYUp ? vector.applyMatrix4(sourceRotation) : vector;
}

function applySun(direction) {
  const { center, size } = getModelBounds(modelGroup);
  const radius = Math.max(1, size.length() * 0.55);
  const distance = 2 * radius + 1;
  const position = center.clone().addScaledVector(
    sourceYUp ? direction.clone().applyMatrix4(sourceRotation) : direction, distance);
  const shadowCamera = dir.shadow.camera;
  const visible = direction.z > 0;
  const changed = !dir.position.equals(position) || !dir.target.position.equals(center) ||
    shadowCamera.right !== radius || dir.visible !== visible || dir.castShadow !== siteShadows.checked;
  dir.target.position.copy(center);
  dir.position.copy(position);
  shadowCamera.left = shadowCamera.bottom = -radius;
  shadowCamera.right = shadowCamera.top = radius;
  shadowCamera.near = Math.max(0.01, distance - radius);
  shadowCamera.far = distance + radius;
  shadowCamera.updateProjectionMatrix();
  dir.visible = visible;
  dir.castShadow = siteShadows.checked;
  if (changed) requestRender(true);
}

function updateSolarTime() {
  if (!solarView || !siteTime.value || !siteOffset.value) return;
  const offset = Number(siteOffset.value) + Number(siteDst.checked);
  const date = new Date(Date.parse(siteTime.value + 'Z') - offset * 3600000);
  if (!Number.isFinite(date.getTime())) return;
  applySun(new THREE.Vector3(...solarDirection(
    date, solarView.Latitude, solarView.Longitude, solarView.NorthAngle)).normalize());
}

for (const control of [siteTime, siteOffset, siteDst]) control.addEventListener('change', updateSolarTime);
siteShadows.addEventListener('change', () => {
  dir.castShadow = siteShadows.checked;
  requestRender(dir.castShadow);
});

const objectPanel = document.getElementById('model-objects');
const sectionPanel = document.getElementById('model-sections');
const annotationToggle = document.getElementById('show-annotations');
const guidesToggle = document.getElementById('show-guides');
const objectNodes = new Map();
let sectionOverlay;
let sectionStyle;
let viewSky;
const savedFinishes = new WeakMap();
let reflections;
const sectionInputs = [];
const annotationLabels = [];
let activeSectionPlanes = [];
const projected = new THREE.Vector3();

function setNodeVisibility(node) {
  const visible = node.userData.tagShown !== false &&
    node.userData.manuallyShown !== false && node.userData.sceneShown !== false &&
    node.userData.isolatedShown !== false;
  if (node.visible !== visible) {
    node.visible = visible;
    requestRender(true);
  }
}

function isolateObject(selected) {
  for (const [id, node] of objectNodes) {
    node.userData.isolatedShown = !selected || sectionOwns(node, selected) ||
      sectionOwns(objectNodes.get(selected), id);
    setNodeVisibility(node);
  }
  if (sectionInputs.length) applySections();
}
document.getElementById('clear-isolation').addEventListener('click', () => isolateObject(null));

function checkbox(list, label, checked, update) {
  const row = document.createElement('li');
  const name = document.createElement('label');
  const input = document.createElement('input');
  input.type = 'checkbox';
  input.checked = checked;
  input.addEventListener('change', () => update(input.checked));
  name.append(input, document.createTextNode(' ' + label));
  row.append(name);
  list.append(row);
  return input;
}

function sectionOwns(node, id) {
  for (let parent = node; parent; parent = parent.parent)
    if (parent.userData.modelObject === id) return true;
  return false;
}

function disposeSectionOverlay() {
  if (!sectionOverlay) return;
  scene.remove(sectionOverlay);
  sectionOverlay.traverse((item) => {
    item.geometry?.dispose();
    item.material?.dispose();
  });
  sectionOverlay = undefined;
}

function applySections() {
  disposeSectionOverlay();
  const active = sectionStyle?.DisplaySectionCuts === false ? [] : sectionInputs.filter(({ input }) => input.checked);
  const planes = active.map(({ plane }) => plane);
  const changed = planes.length !== activeSectionPlanes.length ||
    planes.some((plane, index) => plane !== activeSectionPlanes[index]);
  activeSectionPlanes = planes;
  requestRender(changed);
  modelGroup.traverse((node) => {
    if (!node.material) return;
    const scope = new Set();
    for (let parent = node; parent; parent = parent.parent) scope.add(parent.userData.modelObject);
    const planes = active.filter(({ section }) => scope.has(section.owner)).map(({ plane }) => plane);
    const materials = Array.isArray(node.material) ? node.material : [node.material];
    for (const material of materials) {
      material.clippingPlanes = planes.length ? planes : null;
      material.needsUpdate = true;
    }
  });
  if (active.length && (sectionStyle?.SectionCutFilled || sectionStyle?.SectionCutDrawEdges !== false)) {
    sectionOverlay = new THREE.Group();
    for (const { section, plane } of active) {
      const overlay = sectionGeometry(modelGroup, plane, node => sectionOwns(node, section.owner),
        sectionStyle?.SectionCutFilled === true, sectionStyle?.SectionCutDrawEdges !== false,
        sectionStyle?.SectionDefaultFillColor, sectionStyle?.SectionDefaultCutColor);
      overlay.traverse(node => {
        if (node.material) node.material.clippingPlanes = active
          .filter(other => other.plane !== plane && sectionOwns(objectNodes.get(section.owner), other.section.owner))
          .map(other => other.plane);
      });
      sectionOverlay.add(overlay);
    }
    scene.add(sectionOverlay);
  }
}

function setupModelDetails(metadata) {
  disposeSectionOverlay();
  sectionStyle = undefined;
  objectNodes.clear();
  sectionInputs.length = 0;
  activeSectionPlanes = [];
  const objectList = objectPanel.querySelector('ul');
  const sectionList = sectionPanel.querySelector('ul');
  objectList.replaceChildren();
  sectionList.replaceChildren();
  for (const label of annotationLabels.splice(0)) label.element.remove();
  const objectLists = new Map([[0, objectList]]);
  modelGroup.traverse((node) => {
    if (!Number.isInteger(node.userData.modelObject)) return;
    objectNodes.set(node.userData.modelObject, node);
    if (node.userData.modelObject === 0) return;
    const list = objectLists.get(node.parent?.userData.modelObject) ?? objectList;
    const input = checkbox(list, sourceNodeNames.get(node) ?? node.name, true, (visible) => {
      node.userData.manuallyShown = visible;
      setNodeVisibility(node);
      if (sectionInputs.length) applySections();
    });
    const isolate = document.createElement('button');
    isolate.type = 'button';
    isolate.textContent = 'Isolate';
    isolate.addEventListener('click', () => isolateObject(node.userData.modelObject));
    const children = document.createElement('ul');
    input.closest('li').append(isolate, children);
    objectLists.set(node.userData.modelObject, children);
  });
  objectPanel.hidden = !objectList.childElementCount;
  for (const section of metadata?.sections ?? []) {
    if (!Array.isArray(section.plane) || section.plane.length !== 4 ||
        !section.plane.every(Number.isFinite)) continue;
    const [x, y, z, d] = section.plane;
    const plane = new THREE.Plane(new THREE.Vector3(x, y, z), d)
      .normalize().applyMatrix4(sourceToWorld);
    const input = checkbox(sectionList, section.name, section.active, (checked) => {
      if (checked) for (const other of sectionInputs)
        if (other.section.owner === section.owner && other.input !== input) other.input.checked = false;
      applySections();
    });
    sectionInputs.push({ section, plane, input });
  }
  sectionPanel.hidden = !sectionInputs.length;
  if (sectionInputs.length) {
    modelGroup.traverse((node) => {
      if (!node.material) return;
      node.material = Array.isArray(node.material) ? node.material.map(m => m.clone()) : node.material.clone();
    });
    applySections();
  }
  for (const annotation of metadata?.annotations ?? []) {
    const element = document.createElement('span');
    element.textContent = annotation.text ?? "";
    Object.assign(element.style, {
      position: 'fixed', translate: '-50% -50%', pointerEvents: 'none',
      color: 'white', background: 'rgba(20,20,20,.75)', padding: '2px 5px', zIndex: '2',
    });
    document.body.append(element);
    let leader;
    if (annotation.line?.length === 2) {
      const points = annotation.line.map(sourcePoint);
      if (annotation.infinite) {
        const d = points[1].clone().sub(points[0]).normalize();
        const centre = points[0].clone();
        const extent = 100 / modelGroup.scale.x;
        points[0].copy(centre).addScaledVector(d, -extent);
        points[1].copy(centre).addScaledVector(d, extent);
      }
      leader = new THREE.Line(new THREE.BufferGeometry().setFromPoints(points),
        annotation.guide ? new THREE.LineDashedMaterial({color: 0x4488cc, dashSize: 0.3 / modelGroup.scale.x,
          gapSize: 0.15 / modelGroup.scale.x}) : new THREE.LineBasicMaterial({color: 0x202020}));
      if (annotation.guide) leader.computeLineDistances();
      modelGroup.add(leader);
    }
    annotationLabels.push({ element, annotation, leader });
  }
  document.getElementById('annotation-control').hidden = !annotationLabels.some(a => !a.annotation.guide);
  document.getElementById('guides-control').hidden = !annotationLabels.some(a => a.annotation.guide);
}

function positionAnnotations() {
  for (const { element, annotation, leader } of annotationLabels) {
    let visible = annotation.guide ? guidesToggle.checked : annotationToggle.checked;
    for (let node = objectNodes.get(annotation.owner); node; node = node.parent)
      visible &&= node.visible;
    if (annotation.position) {
      projected.copy(sourcePoint(annotation.position));
      modelGroup.localToWorld(projected);
      for (const { input, plane, section } of sectionInputs) {
        if (!input.checked) continue;
        for (let node = objectNodes.get(annotation.owner); node; node = node.parent)
          if (node.userData.modelObject === section.owner && plane.distanceToPoint(projected) < 0) visible = false;
      }
      projected.project(camera);
      visible &&= Math.abs(projected.x) <= 1 && Math.abs(projected.y) <= 1 && Math.abs(projected.z) <= 1;
      element.style.left = ((projected.x + 1) * 50) + '%';
      element.style.top = ((1 - projected.y) * 50) + '%';
    } else if (annotation.screen) {
      element.style.left = (annotation.screen[0] * 100) + '%';
      element.style.top = (annotation.screen[1] * 100) + '%';
    }
    element.hidden = !visible || (!annotation.position && !annotation.screen);
    if (leader) leader.visible = visible;
  }
}

function applyViewStyle(style) {
  viewSky?.dispose();
  viewSky = undefined;
  if (style.DrawHorizon && Number.isInteger(style.SkyColor)) {
    const canvas = document.createElement('canvas');
    canvas.width = 2;
    canvas.height = 256;
    const context = canvas.getContext('2d');
    const colors = context.createLinearGradient(0, 0, 0, 256);
    const css = value => '#' + new THREE.Color(value).getHexString();
    colors.addColorStop(0, css(style.SkyColor));
    colors.addColorStop(0.5, css(style.HorizonColor ?? style.BackgroundColor ?? 0xffffff));
    colors.addColorStop(1, css(style.DrawGround ? style.GroundColor ?? 0xffffff :
      style.BackgroundColor ?? 0xffffff));
    context.fillStyle = colors;
    context.fillRect(0, 0, 2, 256);
    viewSky = new THREE.CanvasTexture(canvas);
    viewSky.colorSpace = THREE.SRGBColorSpace;
    scene.background = viewSky;
  } else if (Number.isInteger(style.BackgroundColor)) {
    scene.background = new THREE.Color(style.BackgroundColor);
  }
  if (groundPlane) {
    if (typeof style.DrawGround === 'boolean') groundPlane.visible = style.DrawGround;
    if (Number.isInteger(style.GroundColor)) groundPlane.material.color.setHex(style.GroundColor);
  }
  scene.fog = style.DisplayFog && style.FogEndDist > style.FogStartDist
    ? new THREE.Fog(style.FogColor ?? style.BackgroundColor ?? 0xffffff,
                    style.FogStartDist * modelGroup.scale.x, style.FogEndDist * modelGroup.scale.x)
    : null;
  if (typeof style.DisplayText === 'boolean') annotationToggle.checked = style.DisplayText || style.DisplayDims;
  if (typeof style.HideConstructionGeometry === 'boolean') guidesToggle.checked = !style.HideConstructionGeometry;
  if (Number.isInteger(style.EdgeDisplayMode)) {
    edgesToggleEl.checked = style.EdgeDisplayMode === 1;
    contoursToggleEl.checked = style.EdgeDisplayMode !== 0;
    edgesToggleEl.dispatchEvent(new Event('change'));
    contoursToggleEl.dispatchEvent(new Event('change'));
  }
  const monochrome = style.RenderMode === 1 || style.RenderMode === 5;
  const wireframe = style.RenderMode === 0;
  modelGroup.traverse(mesh => {
    if (!mesh.isMesh) return;
    for (const material of [mesh.material].flat()) {
      if (!material?.isMeshStandardMaterial) continue;
      if (!savedFinishes.has(material)) savedFinishes.set(material, {
        color: material.color.clone(), map: material.map, roughness: material.roughness,
        metalness: material.metalness, roughnessMap: material.roughnessMap,
        metalnessMap: material.metalnessMap, normalMap: material.normalMap, aoMap: material.aoMap,
      });
      const finish = savedFinishes.get(material);
      if (mesh.castShadow && (material.wireframe !== wireframe ||
          (material.alphaTest > 0 && material.map !== (monochrome ? null : finish.map))))
        requestRender(true);
      material.wireframe = wireframe;
      for (const key of ['map', 'roughnessMap', 'metalnessMap', 'normalMap', 'aoMap'])
        material[key] = monochrome ? null : finish[key];
      material.color.copy(finish.color);
      if (monochrome) material.color.setHex(style.FaceFrontColor ?? 0xc8c8c8);
      material.roughness = monochrome ? 1 : finish.roughness;
      material.metalness = monochrome ? 0 : finish.metalness;
      material.needsUpdate = true;
    }
  });
}

function selectSavedView(index) {
  const view = savedViews[index];
  if (!view || !modelGroup) return;
  requestRender();
  const pose = view.camera;
  if (pose && [pose.eye, pose.target, pose.up].every(v =>
      Array.isArray(v) && v.length === 3 && v.every(Number.isFinite))) {
    const aspect = window.innerWidth / window.innerHeight;
    if (!pose.perspective && pose.height > 0) {
      const height = pose.height * modelGroup.scale.y;
      camera = new THREE.OrthographicCamera(-height * aspect / 2, height * aspect / 2,
                                             height / 2, -height / 2, camera.near, camera.far);
      controls.object = camera;
    } else if (!camera.isPerspectiveCamera) {
      camera = new THREE.PerspectiveCamera(60, aspect, camera.near, camera.far);
      controls.object = camera;
    }
    const target = modelGroup.localToWorld(sourcePoint(pose.target));
    camera.position.copy(modelGroup.localToWorld(sourcePoint(pose.eye)));
    camera.up.copy(sourcePoint(pose.up));
    if (camera.isPerspectiveCamera && Number.isFinite(pose.fov) && pose.fov > 0 && pose.fov < 180) {
      camera.fov = pose.vertical ? pose.fov :
        THREE.MathUtils.radToDeg(2 * Math.atan(
          Math.tan(THREE.MathUtils.degToRad(pose.fov / 2)) / (pose.aspect || camera.aspect)));
      camera.updateProjectionMatrix();
    }
    const near = pose.near * modelGroup.scale.y;
    const far = pose.far * modelGroup.scale.y;
    if (near > 0 && far > near) {
      camera.near = near;
      camera.far = far;
      camera.updateProjectionMatrix();
      syncFarSlider();
    }
    camera.lookAt(target);
  }
  modelGroup.traverse(node => {
    if (typeof node.userData.hidden !== 'string') return;
    node.userData.sceneShown = node.userData.hidden[index] !== '1';
    setNodeVisibility(node);
  });
  if (view.tags) {
    for (const layer of layerNodes) {
      if (typeof view.tags[layer.name] !== 'boolean') continue;
      layer.node.userData.tagShown = view.tags[layer.name];
      setNodeVisibility(layer.node);
    }
    buildLayersPanel();
  }
  if (view.style) sectionStyle = view.style;
  if (Array.isArray(view.sections)) {
    for (const { section, input } of sectionInputs) input.checked = view.sections.includes(section.id);
    applySections();
  } else if (index === 0 && sectionInputs.length) {
    for (const { section, input } of sectionInputs) input.checked = section.active;
    applySections();
  } else if (sectionInputs.length && view.style) applySections();
  if (view.style) applyViewStyle(view.style);
  if (typeof view.DisplayOnAllFaces === 'boolean')
    modelGroup.traverse(node => {
      if (node.isMesh) node.receiveShadow = view.DisplayOnAllFaces && node.userData.receivesModelShadow;
    });
  if (groundPlane && typeof view.DisplayOnGroundPlane === 'boolean')
    groundPlane.receiveShadow = view.DisplayOnGroundPlane;
  const sun = view.sun;
  if (!sun && index !== 0) return;
  solarView = [view.Latitude, view.Longitude, view.epoch].every(Number.isFinite) ? view : null;
  solarControls.hidden = !solarView;
  updateLightIntensity();
  if (solarView) {
    siteOffset.value = view.TZOffset ?? 0;
    siteDst.checked = view.DaylightSavings === true;
    // SketchUp stores its shadow clock as local wall time encoded in epoch seconds.
    siteTime.value = new Date(view.epoch * 1000).toISOString().slice(0, 19);
  }
  if (Array.isArray(sun?.direction) && sun.direction.length === 3 &&
      sun.direction.every(Number.isFinite)) {
    siteShadows.checked = sun.castShadow === true;
    applySun(new THREE.Vector3(...sun.direction).normalize());
  }
}
scenePicker.addEventListener('change', () => selectSavedView(Number(scenePicker.value)));
document.getElementById('restore-view').addEventListener('click', () => selectSavedView(Number(scenePicker.value)));

function collectLayerNodes(obj, out) {
  obj.traverse((node) => {
    const name = sourceNodeNames.get(node) ?? node.name;
    if (node.userData.tag) out.push({ node, name: LAYER_PREFIX + node.userData.tag });
    else if (name?.startsWith(LAYER_PREFIX)) out.push({ node, name });
  });
}

function buildLayersPanel() {
  layersListEl.innerHTML = '';
  layerNodes = [];
  if (!modelGroup) return;
  const nodes = [];
  collectLayerNodes(modelGroup, nodes);
  const byName = new Map();
  for (const { node, name } of nodes) {
    const layerName = name.slice(LAYER_PREFIX.length) || 'Layer';
    layerNodes.push({ name: layerName, node });
    if (!byName.has(layerName)) byName.set(layerName, []);
    byName.get(layerName).push(node);
  }
  const folderLists = new Map();
  for (const [name, objects] of byName) {
    let list = layersListEl;
    for (const folder of tagFolders?.[name] ?? []) {
      if (!folderLists.has(folder.id)) {
        const row = document.createElement('li');
        const section = document.createElement('details');
        const label = document.createElement('summary');
        label.textContent = folder.name;
        const children = document.createElement('ul');
        section.append(label, children);
        row.append(section);
        list.append(row);
        folderLists.set(folder.id, children);
      }
      list = folderLists.get(folder.id);
    }
    checkbox(list, name, objects.some(obj => obj.userData.tagShown !== false), (visible) => {
      for (const obj of objects) {
        obj.userData.tagShown = visible;
        setNodeVisibility(obj);
      }
      if (sectionInputs.length) applySections();
    });
  }
  if (sourceFile) {
    for (const [name, visible] of Object.entries(savedViews[0]?.tags ?? {})) {
      if (visible || byName.has(name)) continue;
      const button = document.createElement('button');
      button.type = 'button';
      button.textContent = 'Include ' + name;
      button.addEventListener('click', () => {
        includedTags.add(name);
        convertAndLoadSkp(sourceFile);
      });
      const row = document.createElement('li');
      row.append(button);
      layersListEl.append(row);
    }
  }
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
  disposeSectionOverlay();
  viewSky?.dispose();
  viewSky = undefined;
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
    const geometries = new Set();
    const materials = new Set();
    const textures = new Set();
    modelGroup.traverse((node) => {
      if (node.geometry) geometries.add(node.geometry);
      for (const material of [node.material, node.customDepthMaterial].flat()) {
        if (!material || material === EDGES_MATERIAL) continue;
        materials.add(material);
        for (const value of [...Object.values(material), ...Object.values(savedFinishes.get(material) ?? {})])
          if (value?.isTexture) textures.add(value);
      }
    });
    for (const geometry of geometries) geometry.dispose();
    for (const material of materials) material.dispose();
    for (const texture of textures) texture.dispose();
    modelGroup = null;
  }
}

function getModelBounds(group) {
  bbox.makeEmpty();
  const addBounds = (obj) => {
    if (obj.isMesh && obj.geometry) {
      if (!obj.geometry.boundingBox) obj.geometry.computeBoundingBox();
      bbox.union(obj.geometry.boundingBox.clone().applyMatrix4(obj.matrixWorld));
    }
  };
  group.traverseVisible(addBounds);
  if (bbox.isEmpty()) group.traverse(addBounds);
  bbox.getCenter(bboxCenter);
  bbox.getSize(bboxSize);
  return { center: bboxCenter.clone(), size: bboxSize.clone() };
}

function centerAndScaleModel(group) {
  const { center, size } = getModelBounds(group);
  const maxDim = Math.max(size.x, size.y, size.z);
  const scale = maxDim > 0 ? 50 / maxDim : 1;
  group.position.sub(center.multiplyScalar(scale));
  group.scale.multiplyScalar(scale);
  group.updateMatrixWorld(true);
  return getModelBounds(group);
}

function resetCamera() {
  if (!modelGroup) return;
  if (!camera.isPerspectiveCamera) {
    camera = new THREE.PerspectiveCamera(60, window.innerWidth / window.innerHeight, camera.near, camera.far);
    controls.object = camera;
  }
  camera.up.set(0, 1, 0);
  camera.fov = 60;
  camera.updateProjectionMatrix();
  const { center, size } = getModelBounds(modelGroup);
  const d = Math.max(size.x, size.y, size.z) * 1.2;
  camera.position.set(center.x + d * 0.7, center.y + d * 0.5, center.z + d * 0.7);
  camera.lookAt(center);
  requestRender();
}

function loadModelFromBlob(blob, sequence = ++importSequence) {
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
          if (sequence !== importSequence) return;
          if (!gltf.asset) gltf.asset = { version: '2.0' };
          disposeModel();
          const usesMetal = gltf.parser.json.materials?.some(m =>
            Number(m.pbrMetallicRoughness?.metallicFactor) > 0);
          if (usesMetal && !reflections) {
            const room = new RoomEnvironment();
            const generator = new THREE.PMREMGenerator(renderer);
            reflections = generator.fromScene(room);
            generator.dispose();
            room.dispose();
          }
          scene.environment = usesMetal ? reflections?.texture ?? null : null;
          const metadata = gltf.userData?.drawdown;
          sourceYUp = metadata?.yUp === true;
          tagFolders = metadata?.tagFolders;
          modelGroup = gltf.scenes?.[metadata?.scene] ?? gltf.scene;
          scene.background = bgTexture;
          scene.fog = null;
          sourceNodeNames = new WeakMap();
          modelGroup.traverse((node) => {
            const index = gltf.parser.associations.get(node)?.nodes;
            const name = gltf.parser.json.nodes?.[index]?.name;
            if (typeof name === 'string') sourceNodeNames.set(node, name);
          });
          savedViews = metadata?.version === 1 && Array.isArray(metadata.views) ? metadata.views : [];
          solarControls.hidden = true;
          solarView = null;
          scenePicker.replaceChildren(...savedViews.map((view, i) =>
            new Option(view.camera?.twoPoint ? view.name + " (two-point approximation)" : view.name, String(i))));
          scenePicker.parentElement.hidden = !savedViews.length;
          dir.target.position.set(0, 0, 0);
          dir.position.set(20, 40, 20);
          dir.visible = true;
          dir.castShadow = true;
          scene.add(modelGroup);
          modelGroup.updateMatrixWorld(true);
          modelGroup.traverse((obj) => {
            if (obj.isMesh) {
              const shadowMaterials = Array.isArray(obj.material) ? obj.material : [obj.material];
              let casts = true;
              let receives = true;
              for (let owner = obj; owner; owner = owner.parent) {
                casts &&= owner.userData.castsShadows !== false;
                receives &&= owner.userData.receivesShadows !== false;
              }
              obj.castShadow = casts && shadowMaterials.some(material =>
                !material?.transparent || Boolean(material.map && material.opacity >= 0.999));
              for (const material of shadowMaterials) {
                if (material?.transparent && material.map && material.opacity >= 0.999)
                  material.alphaTest = Math.max(material.alphaTest, 0.015);
              }
              obj.userData.receivesModelShadow = receives;
              obj.receiveShadow = receives;
              const mats = Array.isArray(obj.material) ? obj.material : [obj.material];
              let hasTransparent = false;
              mats.forEach((m) => {
                if (!m) return;
                if (!metadata && m.roughness !== undefined) m.roughness = 1;
                if (!metadata && m.metalness !== undefined) m.metalness = 0;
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
          const initialTags = savedViews[0]?.tags;
          if (initialTags) {
            const tagged = [];
            collectLayerNodes(modelGroup, tagged);
            for (const { node, name } of tagged) {
              const visible = initialTags[name.slice(LAYER_PREFIX.length)];
              if (typeof visible === 'boolean') node.userData.tagShown = visible;
              setNodeVisibility(node);
            }
          }
          modelGroup.traverse(node => {
            if (typeof node.userData.hidden === 'string') {
              node.userData.sceneShown = node.userData.hidden[0] !== '1';
              setNodeVisibility(node);
            }
          });
          centerAndScaleModel(modelGroup);
          sourceToWorld.copy(modelGroup.matrixWorld);
          if (sourceYUp) sourceToWorld.multiply(sourceRotation);
          contourNodes = [];
          modelGroup.traverse((obj) => {
            if ((sourceNodeNames.get(obj) ?? obj.name) === 'ContourLines') contourNodes.push(obj);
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
          maxFarMetres = defaultFar;
          camera.far = defaultFar;
          updateNearPlane();
          syncFarSlider();
          resetCamera();
          buildLayersPanel();
          setupModelDetails(metadata);
          selectSavedView(0);
          requestRender(true);
          setStatus('Model loaded. WASD move · R/F up/down · Drag to look · Arrows · Q/E roll');
          setLoading(false);
        },
        (err) => {
          if (sequence !== importSequence) return;
          setStatus('Failed to load: ' + (err.message || 'Unknown error'));
          setLoading(false);
        }
      );
    })
    .catch((err) => {
      if (sequence !== importSequence) return;
      setStatus('Failed to load: ' + (err.message || 'Unknown error'));
      setLoading(false);
    });
}

let sourceFile;
let importSequence = 0;
const includedTags = new Set();

async function convertAndLoadSkp(file) {
  const sequence = ++importSequence;
  setLoading(true);
  setStatus('Converting .skp…');
  const form = new FormData();
  form.append('file', file);
  if (includedTags.size) form.append('includeHiddenTags', JSON.stringify([...includedTags]));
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
    if (sequence === importSequence) loadModelFromBlob(blob, sequence);
  } catch (e) {
    if (sequence !== importSequence) return;
    setStatus('Convert failed: ' + (e.message || 'Server not available'));
    setLoading(false);
  }
}

resetBtn.addEventListener('click', resetCamera);

fileSkp.addEventListener('change', (e) => {
  const file = e.target.files?.[0];
  if (file) {
    sourceFile = file;
    includedTags.clear();
    convertAndLoadSkp(file);
  }
  e.target.value = '';
});

fileGlb.addEventListener('change', (e) => {
  const file = e.target.files?.[0];
  if (file) {
    sourceFile = undefined;
    includedTags.clear();
    loadModelFromBlob(file);
  }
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
    requestRender();
  });
}
if (contoursToggleEl) {
  contoursToggleEl.addEventListener('change', () => {
    const on = !!contoursToggleEl.checked;
    let affectsShadows = false;
    for (const node of contourNodes) {
      if (node.visible === on) continue;
      node.visible = on;
      node.traverse(child => { affectsShadows ||= child.castShadow; });
    }
    requestRender(affectsShadows);
  });
}
updateLightIntensity();
updateExposure();
updateNearPlane();
updateSkyTint();
updateAmbientTint();

// Resize
const controlsBar = document.getElementById('ui');
new ResizeObserver(() => { panelsEl.style.top = controlsBar.offsetHeight + 'px'; }).observe(controlsBar);
window.addEventListener('resize', () => {
  const aspect = window.innerWidth / window.innerHeight;
  if (camera.isPerspectiveCamera) camera.aspect = aspect;
  else {
    camera.right = camera.top * aspect;
    camera.left = -camera.right;
  }
  camera.updateProjectionMatrix();
  renderer.setSize(window.innerWidth, window.innerHeight);
  requestRender();
});

// FlyControls r187 tracks input separately from the camera updates in update().
function navigating() {
  return controls._moveVector.lengthSq() > 0 || controls._rotationVector.lengthSq() > 0;
}

function wakeNavigation() {
  if (!navigating()) {
    previousFrameTime = undefined;
    return;
  }
  previousFrameTime ??= performance.now();
  scheduleFrame();
}

const dragPointers = new Set();
canvas.addEventListener('pointerdown', event => {
  dragPointers.add(event.pointerId);
  canvas.setPointerCapture(event.pointerId);
  controls._status = dragPointers.size;
});
canvas.addEventListener('pointermove', wakeNavigation);
for (const type of ['pointerup', 'pointercancel', 'lostpointercapture']) {
  canvas.addEventListener(type, event => {
    if (dragPointers.delete(event.pointerId) && type === 'lostpointercapture') {
      controls._moveState.yawLeft = controls._moveState.pitchDown = 0;
      controls._updateRotationVector();
    }
    controls._status = dragPointers.size;
    wakeNavigation();
  });
}
window.addEventListener('keydown', wakeNavigation);
window.addEventListener('keyup', wakeNavigation);

function stopNavigation() {
  for (const key of Object.keys(controls._moveState)) controls._moveState[key] = 0;
  controls._updateMovementVector();
  controls._updateRotationVector();
  controls._status = 0;
  const pointers = [...dragPointers];
  dragPointers.clear();
  for (const id of pointers) {
    if (canvas.hasPointerCapture(id)) canvas.releasePointerCapture(id);
  }
  previousFrameTime = undefined;
}

function cancelFrame() {
  if (pendingFrame !== undefined) cancelAnimationFrame(pendingFrame);
  pendingFrame = undefined;
}

window.addEventListener('blur', stopNavigation);
document.addEventListener('visibilitychange', () => {
  if (document.hidden) {
    stopNavigation();
    cancelFrame();
  } else {
    requestRender();
  }
});
canvas.addEventListener('webglcontextlost', () => {
  contextLost = true;
  stopNavigation();
  cancelFrame();
});
canvas.addEventListener('webglcontextrestored', () => {
  contextLost = false;
  requestRender(true);
});
for (const toggle of [annotationToggle, guidesToggle])
  toggle.addEventListener('change', () => requestRender());

function drawFrame() {
  pendingFrame = undefined;
  if (document.hidden || contextLost) return;
  const moving = navigating();
  if (moving) {
    const now = performance.now();
    const delta = Math.min(50, now - (previousFrameTime ?? now)) / 1000;
    previousFrameTime = now;
    controls.movementSpeed = getMovementSpeed();
    controls.update(delta);
  } else {
    previousFrameTime = undefined;
  }
  if (dirty || moving) {
    dirty = false;
    camera.updateMatrixWorld();
    positionAnnotations();
    renderer.render(scene, camera);
  }
  if (moving) scheduleFrame();
}

requestRender(true);
