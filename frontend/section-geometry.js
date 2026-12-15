import * as THREE from 'three';

// Work in the same world coordinates as the renderer's clipping plane.
export function sectionGeometry(root, plane, owns, fill, edges, fillColor = 0x777777, cutColor = 0x252525) {
  const epsilon = 0.00001;
  const vertices = new Map();
  const segments = new Map();
  const a = new THREE.Vector3();
  const b = new THREE.Vector3();
  const c = new THREE.Vector3();
  const keyOf = p => p.toArray().map(x => Math.round(x / epsilon)).join(',');
  root.traverseVisible(mesh => {
    if (!mesh.isMesh || !owns(mesh)) return;
    const positions = mesh.geometry.getAttribute('position');
    if (!positions) return;
    if (!mesh.geometry.boundingBox) mesh.geometry.computeBoundingBox();
    if (!mesh.geometry.boundingBox.clone().applyMatrix4(mesh.matrixWorld).intersectsPlane(plane)) return;
    const index = mesh.geometry.index;
    for (let i = 0; i + 2 < (index?.count ?? positions.count); i += 3) {
      const points = [a, b, c].map((p, j) => p.fromBufferAttribute(positions, index ? index.getX(i + j) : i + j)
        .applyMatrix4(mesh.matrixWorld));
      const d = points.map(p => plane.distanceToPoint(p));
      if (!d.some(x => x < -epsilon) || !d.some(x => x > epsilon)) continue;
      const hits = new Map();
      for (let j = 0; j < 3; j++) {
        const k = (j + 1) % 3;
        let hit;
        if (Math.abs(d[j]) <= epsilon) hit = points[j].clone();
        else if (d[j] * d[k] < 0) hit = points[j].clone().lerp(points[k], d[j] / (d[j] - d[k]));
        if (hit) hits.set(keyOf(hit), hit);
      }
      if (hits.size !== 2) continue;
      const ids = [...hits.keys()].sort();
      for (const [id, hit] of hits) vertices.set(id, hit);
      segments.set(ids.join('|'), ids);
    }
  });
  const result = new THREE.Group();
  if (edges && segments.size) {
    const points = [...segments.values()].flatMap(ids => ids.map(id => vertices.get(id)));
    result.add(new THREE.LineSegments(new THREE.BufferGeometry().setFromPoints(points),
      new THREE.LineBasicMaterial({ color: cutColor })));
  }
  if (!fill) return result;
  const links = new Map();
  for (const ids of segments.values()) {
    for (let i = 0; i < 2; ++i) {
      if (!links.has(ids[i])) links.set(ids[i], []);
      links.get(ids[i]).push(ids[1 - i]);
    }
  }
  const axis = Math.abs(plane.normal.y) < 0.9 ? new THREE.Vector3(0, 1, 0) : new THREE.Vector3(1, 0, 0);
  const u = axis.cross(plane.normal).normalize();
  const v = plane.normal.clone().cross(u);
  const visited = new Set();
  const loops = [];
  for (const start of links.keys()) {
    if (visited.has(start)) continue;
    const loop = [];
    let previous, id = start;
    while (id !== undefined && !visited.has(id)) {
      visited.add(id);
      loop.push(vertices.get(id));
      const neighbours = links.get(id);
      const next = neighbours.length === 2 ? neighbours.find(n => n !== previous) : undefined;
      previous = id;
      id = next;
    }
    if (id !== start || loop.length < 3) continue;
    const projected = loop.map(p => new THREE.Vector2(p.dot(u), p.dot(v)));
    loops.push({ loop, projected, area: Math.abs(THREE.ShapeUtils.area(projected)) });
  }
  const contains = (polygon, point) => {
    let inside = false;
    for (let i = 0, j = polygon.length - 1; i < polygon.length; j = i++) {
      const a = polygon[i], b = polygon[j];
      if ((a.y > point.y) !== (b.y > point.y) &&
          point.x < (b.x - a.x) * (point.y - a.y) / (b.y - a.y) + a.x) inside = !inside;
    }
    return inside;
  };
  loops.sort((a, b) => b.area - a.area);
  const triangles = [];
  for (let i = 0; i < loops.length; ++i) {
    const outer = loops[i];
    outer.parent = -1;
    for (let j = i - 1; j >= 0; --j) {
      if (!contains(loops[j].projected, outer.projected[0])) continue;
      outer.parent = j;
      break;
    }
    outer.depth = outer.parent < 0 ? 0 : loops[outer.parent].depth + 1;
  }
  for (let i = 0; i < loops.length; ++i) {
    const outer = loops[i];
    if (outer.depth % 2) continue;
    const holes = loops.filter(loop => loop.parent === i);
    const points = outer.loop.concat(...holes.map(hole => hole.loop));
    for (const row of THREE.ShapeUtils.triangulateShape(outer.projected, holes.map(hole => hole.projected))) {
      for (const index of row) triangles.push(...points[index].toArray());
    }
  }
  if (triangles.length) {
    const geometry = new THREE.BufferGeometry();
    geometry.setAttribute('position', new THREE.Float32BufferAttribute(triangles, 3));
    result.add(new THREE.Mesh(geometry, new THREE.MeshBasicMaterial({ color: fillColor, side: THREE.DoubleSide })));
  }
  return result;
}
