/**
 * skp2glb - Convert SketchUp .skp to glTF binary (.glb) using Trimble SketchUp C API.
 * Exports geometry, materials (colors + textures), UVs, and layer structure.
 * Usage: skp2glb.exe <input.skp> <output.glb>
 *
 * Requires SketchUp Desktop SDK (Windows). Set SKETCHUP_SDK_ROOT to SDK root when building.
 */

#include <cstdio>
#include <cstring>
#include <cmath>
#include <array>
#include <vector>
#include <string>
#include <map>
#include <set>
#include <unordered_map>

#include "SketchUpAPI/sketchup.h"
#define TINYGLTF_IMPLEMENTATION
#define TINYGLTF_NO_STB_IMAGE
/* Enable stb_image_write for PNG encoding of textures (header in third_party, impl in stb_image_write_impl.c) */
#include "tiny_gltf.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

// SketchUp uses inches internally; glTF uses meters. 1 inch = 0.0254 m.
const double INCH_TO_METER = 0.0254;

struct MaterialKey {
  long texture_id;  // -1 if solid color
  unsigned char color_r, color_g, color_b, color_a;
  bool operator==(const MaterialKey& o) const {
    return texture_id == o.texture_id && color_r == o.color_r &&
           color_g == o.color_g && color_b == o.color_b && color_a == o.color_a;
  }
};

struct MaterialKeyHash {
  size_t operator()(const MaterialKey& k) const {
    size_t h = static_cast<size_t>(k.texture_id + 1);
    h ^= (k.color_r << 0) | (k.color_g << 8) | (k.color_b << 16) | (k.color_a << 24);
    return h;
  }
};

struct LayerMaterialKey {
  int layer_index;
  MaterialKey material_key;
  bool operator==(const LayerMaterialKey& o) const {
    return layer_index == o.layer_index && material_key == o.material_key;
  }
};

struct LayerMaterialKeyHash {
  size_t operator()(const LayerMaterialKey& k) const {
    return MaterialKeyHash()(k.material_key) ^ (static_cast<size_t>(k.layer_index) << 20);
  }
};

struct GeometryChunk {
  std::vector<float> positions;
  std::vector<float> normals;
  std::vector<float> uvs;
  std::vector<unsigned int> indices;
  int material_index;
};

struct LineSeg {
  float p0[3], p1[3];
  unsigned char r, g, b, a;
};

// glTF baseColorFactor is linear; SketchUp gives sRGB. Convert sRGB -> linear for R,G,B.
static float srgb_to_linear(unsigned char c) {
  float v = c / 255.0f;
  if (v <= 0.04045f) return v / 12.92f;
  return std::pow((v + 0.055f) / 1.055f, 2.4f);
}

SUTransformation identity_transform() {
  SUTransformation t;
  for (int i = 0; i < 16; i++) t.values[i] = 0.0;
  t.values[0] = 1.0;
  t.values[5] = 1.0;
  t.values[10] = 1.0;
  t.values[15] = 1.0;
  return t;
}

SUTransformation combine_transform(const SUTransformation* parent, const SUTransformation* local) {
  if (!parent) return *local;
  SUTransformation out = identity_transform();
  SUTransformationMultiply(parent, local, &out);
  return out;
}

std::string get_layer_name(SULayerRef layer_ref) {
  std::string out;
  SUStringRef str = SU_INVALID;
  if (SUStringCreate(&str) != SU_ERROR_NONE) return out;
  if (SULayerGetName(layer_ref, &str) != SU_ERROR_NONE) { SUStringRelease(&str); return out; }
  size_t len = 0;
  SUStringGetUTF8Length(str, &len);
  if (len > 0) {
    out.resize(len + 1);
    SUStringGetUTF8(str, len + 1, &out[0], &len);
    out.resize(len);
  }
  SUStringRelease(&str);
  return out;
}

int get_layer_index_for_drawing_element(SUDrawingElementRef draw,
                                        const std::vector<std::string>& layer_names) {
  SULayerRef layer_ref = SU_INVALID;
  if (SUDrawingElementGetLayer(draw, &layer_ref) != SU_ERROR_NONE) return 0;
  if (!SUIsValid(layer_ref)) return 0;
  std::string name = get_layer_name(layer_ref);
  for (size_t i = 0; i < layer_names.size(); i++)
    if (layer_names[i] == name) return static_cast<int>(i);
  return 0;
}

static bool visible(SUDrawingElementRef element) {
  bool hidden = false;
  if (SUDrawingElementGetHidden(element, &hidden) == SU_ERROR_NONE && hidden) return false;
  SULayerRef layer = SU_INVALID;
  if (SUDrawingElementGetLayer(element, &layer) != SU_ERROR_NONE) return true;
  bool shown = true;
  if (SULayerGetVisibility(layer, &shown) == SU_ERROR_NONE && !shown) return false;
  SULayerFolderRef folder = SU_INVALID;
  SULayerGetParentLayerFolder(layer, &folder);
  while (SUIsValid(folder)) {
    if (SULayerFolderGetVisibility(folder, &shown) == SU_ERROR_NONE && !shown) return false;
    SULayerFolderRef parent = SU_INVALID;
    SULayerFolderGetParentLayerFolder(folder, &parent);
    folder = parent;
  }
  return true;
}

struct InheritedPaint {
  SUMaterialRef material = SU_INVALID;
  SUEntityRef owner = SU_INVALID;
};

static InheritedPaint inherited_paint(SUDrawingElementRef element, SUEntityRef owner,
                                      InheritedPaint parent) {
  SUMaterialRef material = SU_INVALID;
  if (SUDrawingElementGetMaterial(element, &material) == SU_ERROR_NONE && SUIsValid(material))
    return {material, owner};
  return parent;
}

static MaterialKey face_paint(SUFaceRef face, bool front, long texture_id,
                              SUTextureWriterRef writer, InheritedPaint paint,
                              SUMeshHelperRef mesh, std::vector<SUPoint3D>& uv, bool& has_uv,
                              size_t vertex_count) {
  MaterialKey key{texture_id, 200, 200, 200, 255};
  SUMaterialRef material = SU_INVALID;
  if (front) SUFaceGetFrontMaterial(face, &material);
  else SUFaceGetBackMaterial(face, &material);
  if (SUIsInvalid(material) && SUIsValid(paint.material)) {
    material = paint.material;
    SUTextureRef texture = SU_INVALID;
    if (SUMaterialGetTexture(material, &texture) == SU_ERROR_NONE) {
      long inherited_id = -1;
      size_t width = 0, height = 0, got = 0;
      double s = 0, t = 0;
      uv.resize(vertex_count);
      const auto result = front ? SUMeshHelperGetFrontSTQCoords(mesh, vertex_count, uv.data(), &got)
                                : SUMeshHelperGetBackSTQCoords(mesh, vertex_count, uv.data(), &got);
      if (result == SU_ERROR_NONE && got == vertex_count &&
          SUTextureGetDimensions(texture, &width, &height, &s, &t) == SU_ERROR_NONE &&
          SUTextureWriterLoadEntity(writer, paint.owner, &inherited_id) == SU_ERROR_NONE) {
        for (auto& point : uv) { point.x *= s; point.y *= t; }
        key.texture_id = inherited_id;
        has_uv = true;
      } else {
        std::fprintf(stderr, "skp2glb: inherited texture mapping unavailable; using material color\n");
        key.texture_id = -1;
      }
    }
  }
  SUColor color;
  if (SUMaterialGetColor(material, &color) == SU_ERROR_NONE) {
    key.color_r = color.red;
    key.color_g = color.green;
    key.color_b = color.blue;
    bool use_opacity = false;
    double opacity = 1.0;
    if (SUMaterialGetUseOpacity(material, &use_opacity) == SU_ERROR_NONE && use_opacity &&
        SUMaterialGetOpacity(material, &opacity) == SU_ERROR_NONE)
      key.color_a = static_cast<unsigned char>(std::lround(opacity * 255.0));
  }
  return key;
}

void append_face_mesh(
    SUFaceRef face,
    SUTextureWriterRef texture_writer,
    const SUTransformation* transform,
    std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
    std::vector<MaterialKey>& material_order,
    int layer_index, InheritedPaint paint) {
  long front_tex_id = -1, back_tex_id = -1;
  bool load_face_ok = (SUTextureWriterLoadFace(texture_writer, face, &front_tex_id, &back_tex_id) == SU_ERROR_NONE);

  SUMeshHelperRef mesh = SU_INVALID;
  bool has_uv = false;
  if (load_face_ok)
    has_uv = (SUMeshHelperCreateWithTextureWriter(&mesh, face, texture_writer) == SU_ERROR_NONE);
  if (!has_uv && SUMeshHelperCreate(&mesh, face) != SU_ERROR_NONE)
    return;

  size_t nVerts = 0, nTris = 0;
  if (SUMeshHelperGetNumVertices(mesh, &nVerts) != SU_ERROR_NONE ||
      SUMeshHelperGetNumTriangles(mesh, &nTris) != SU_ERROR_NONE ||
      nVerts == 0 || nTris == 0) {
    SUMeshHelperRelease(&mesh);
    return;
  }

  std::vector<SUPoint3D> verts(nVerts);
  std::vector<SUVector3D> norms(nVerts);
  std::vector<SUPoint3D> stq(has_uv ? nVerts : 0);
  std::vector<size_t> idx(nTris * 3);
  size_t got = 0;
  if (SUMeshHelperGetVertices(mesh, nVerts, verts.data(), &got) != SU_ERROR_NONE || got != nVerts) {
    SUMeshHelperRelease(&mesh);
    return;
  }
  if (SUMeshHelperGetNormals(mesh, nVerts, norms.data(), &got) != SU_ERROR_NONE || got != nVerts) {
    SUMeshHelperRelease(&mesh);
    return;
  }
  if (has_uv && (SUMeshHelperGetFrontSTQCoords(mesh, nVerts, stq.data(), &got) != SU_ERROR_NONE || got != nVerts)) {
    has_uv = false;
  }
  std::vector<SUPoint3D> stq_back(has_uv ? nVerts : 0);
  bool has_back_uv = false;
  if (has_uv && nVerts > 0 &&
      SUMeshHelperGetBackSTQCoords(mesh, nVerts, stq_back.data(), &got) == SU_ERROR_NONE && got == nVerts) {
    has_back_uv = true;
  }
  if (SUMeshHelperGetVertexIndices(mesh, idx.size(), idx.data(), &got) != SU_ERROR_NONE || got != idx.size()) {
    SUMeshHelperRelease(&mesh);
    return;
  }

  MaterialKey mat_key = face_paint(face, true, front_tex_id, texture_writer,
                                  paint, mesh, stq, has_uv, nVerts);
  SUTransformation inverse;
  const bool invertible = transform && SUTransformationGetInverse(transform, &inverse) == SU_ERROR_NONE;
  bool mirrored = false;
  if (transform) SUTransformationIsMirrored(transform, &mirrored);
  const auto transform_normal = [&](SUVector3D n) {
    if (!invertible) return n;
    const auto& m = inverse.values;
    return SUVector3D{m[0]*n.x + m[1]*n.y + m[2]*n.z,
                      m[4]*n.x + m[5]*n.y + m[6]*n.z,
                      m[8]*n.x + m[9]*n.y + m[10]*n.z};
  };

  LayerMaterialKey lmk;
  lmk.layer_index = layer_index;
  lmk.material_key = mat_key;
  GeometryChunk& chunk = chunks[lmk];
  if (chunk.positions.empty()) {
    chunk.material_index = -1;
    for (size_t i = 0; i < material_order.size(); i++)
      if (material_order[i] == mat_key) { chunk.material_index = static_cast<int>(i); break; }
    if (chunk.material_index < 0) {
      chunk.material_index = static_cast<int>(material_order.size());
      material_order.push_back(mat_key);
    }
  }

  const size_t base = chunk.positions.size() / 3;
  for (size_t i = 0; i < nVerts; i++) {
    SUPoint3D p = verts[i];
    if (transform) SUPoint3DTransform(transform, &p);
    chunk.positions.push_back(static_cast<float>(p.x * INCH_TO_METER));
    chunk.positions.push_back(static_cast<float>(p.y * INCH_TO_METER));
    chunk.positions.push_back(static_cast<float>(p.z * INCH_TO_METER));

    SUVector3D n = transform_normal(norms[i]);
    double len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    if (len > 0.0) { n.x /= len; n.y /= len; n.z /= len; }
    chunk.normals.push_back(static_cast<float>(n.x));
    chunk.normals.push_back(static_cast<float>(n.y));
    chunk.normals.push_back(static_cast<float>(n.z));

    if (has_uv) {
      double q = (stq[i].z > 1e-9) ? stq[i].z : 1.0;
      chunk.uvs.push_back(static_cast<float>(stq[i].x / q));
      chunk.uvs.push_back(1.0f - static_cast<float>(stq[i].y / q));
    } else {
      chunk.uvs.push_back(0.0f);
      chunk.uvs.push_back(0.0f);
    }
  }
  for (size_t i = 0; i < idx.size(); i += 3) {
    chunk.indices.push_back(static_cast<unsigned int>(base + idx[i]));
    chunk.indices.push_back(static_cast<unsigned int>(base + idx[i + (mirrored ? 2 : 1)]));
    chunk.indices.push_back(static_cast<unsigned int>(base + idx[i + (mirrored ? 1 : 2)]));
  }

  MaterialKey back_key = face_paint(face, false, back_tex_id, texture_writer,
                                  paint, mesh, stq_back, has_back_uv, nVerts);

  LayerMaterialKey back_lmk;
  back_lmk.layer_index = layer_index;
  back_lmk.material_key = back_key;
  GeometryChunk& back_chunk = chunks[back_lmk];
  if (back_chunk.positions.empty()) {
    back_chunk.material_index = -1;
    for (size_t i = 0; i < material_order.size(); i++)
      if (material_order[i] == back_key) { back_chunk.material_index = static_cast<int>(i); break; }
    if (back_chunk.material_index < 0) {
      back_chunk.material_index = static_cast<int>(material_order.size());
      material_order.push_back(back_key);
    }
  }

  const size_t back_base = back_chunk.positions.size() / 3;
  for (size_t i = 0; i < nVerts; i++) {
    SUPoint3D p = verts[i];
    if (transform) SUPoint3DTransform(transform, &p);
    back_chunk.positions.push_back(static_cast<float>(p.x * INCH_TO_METER));
    back_chunk.positions.push_back(static_cast<float>(p.y * INCH_TO_METER));
    back_chunk.positions.push_back(static_cast<float>(p.z * INCH_TO_METER));

    SUVector3D n = transform_normal(norms[i]);
    double len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    if (len > 0.0) { n.x /= len; n.y /= len; n.z /= len; }
    back_chunk.normals.push_back(static_cast<float>(-n.x));
    back_chunk.normals.push_back(static_cast<float>(-n.y));
    back_chunk.normals.push_back(static_cast<float>(-n.z));

    if (has_back_uv) {
      double q = (stq_back[i].z > 1e-9) ? stq_back[i].z : 1.0;
      back_chunk.uvs.push_back(static_cast<float>(stq_back[i].x / q));
      back_chunk.uvs.push_back(1.0f - static_cast<float>(stq_back[i].y / q));
    } else {
      back_chunk.uvs.push_back(0.0f);
      back_chunk.uvs.push_back(0.0f);
    }
  }
  for (size_t i = 0; i < idx.size(); i += 3) {
    back_chunk.indices.push_back(static_cast<unsigned int>(back_base + idx[i]));
    back_chunk.indices.push_back(static_cast<unsigned int>(back_base + idx[i + (mirrored ? 1 : 2)]));
    back_chunk.indices.push_back(static_cast<unsigned int>(back_base + idx[i + (mirrored ? 2 : 1)]));
  }

  SUMeshHelperRelease(&mesh);
}

void process_entities(
    SUEntitiesRef entities,
    SUTextureWriterRef texture_writer,
    const SUTransformation* transform,
    std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
    std::vector<MaterialKey>& material_order,
    const std::vector<std::string>& layer_names,
    int layer_index, InheritedPaint paint) {
  size_t num_faces = 0;
  if (SUEntitiesGetNumFaces(entities, &num_faces) == SU_ERROR_NONE && num_faces > 0) {
    std::vector<SUFaceRef> faces(num_faces);
    size_t count = 0;
    if (SUEntitiesGetFaces(entities, num_faces, faces.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        int face_layer = layer_index;
        SUDrawingElementRef draw = SUFaceToDrawingElement(faces[i]);
        if (!visible(draw)) continue;
        const int tag = get_layer_index_for_drawing_element(draw, layer_names);
        if (tag != 0) face_layer = tag;
        append_face_mesh(faces[i], texture_writer, transform, chunks, material_order, face_layer, paint);
      }
    }
  }

  size_t num_groups = 0;
  if (SUEntitiesGetNumGroups(entities, &num_groups) == SU_ERROR_NONE && num_groups > 0) {
    std::vector<SUGroupRef> groups(num_groups);
    size_t count = 0;
    if (SUEntitiesGetGroups(entities, num_groups, groups.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUGroupToDrawingElement(groups[i]))) continue;
        SUEntitiesRef child = SU_INVALID;
        if (SUGroupGetEntities(groups[i], &child) != SU_ERROR_NONE) continue;
        SUTransformation gt = identity_transform();
        if (SUGroupGetTransform(groups[i], &gt) != SU_ERROR_NONE) continue;
        SUTransformation combined = combine_transform(transform, &gt);
        int child_layer = layer_index;
        SUDrawingElementRef draw = SUGroupToDrawingElement(groups[i]);
        const int tag = get_layer_index_for_drawing_element(draw, layer_names);
        if (tag != 0) child_layer = tag;
        process_entities(child, texture_writer, &combined, chunks, material_order,
                         layer_names, child_layer, inherited_paint(draw, SUGroupToEntity(groups[i]), paint));
      }
    }
  }

  size_t num_instances = 0;
  if (SUEntitiesGetNumInstances(entities, &num_instances) == SU_ERROR_NONE && num_instances > 0) {
    std::vector<SUComponentInstanceRef> instances(num_instances);
    size_t count = 0;
    if (SUEntitiesGetInstances(entities, num_instances, instances.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUComponentInstanceToDrawingElement(instances[i]))) continue;
        SUComponentDefinitionRef def = SU_INVALID;
        if (SUComponentInstanceGetDefinition(instances[i], &def) != SU_ERROR_NONE) continue;
        SUEntitiesRef def_entities = SU_INVALID;
        if (SUComponentDefinitionGetEntities(def, &def_entities) != SU_ERROR_NONE) continue;
        SUTransformation it = identity_transform();
        if (SUComponentInstanceGetTransform(instances[i], &it) != SU_ERROR_NONE) continue;
        SUTransformation combined = combine_transform(transform, &it);
        int inst_layer = layer_index;
        SUDrawingElementRef draw = SUComponentInstanceToDrawingElement(instances[i]);
        const int tag = get_layer_index_for_drawing_element(draw, layer_names);
        if (tag != 0) inst_layer = tag;
        process_entities(def_entities, texture_writer, &combined, chunks, material_order,
                         layer_names, inst_layer, inherited_paint(draw, SUComponentInstanceToEntity(instances[i]), paint));
      }
    }
  }
}

static void get_edge_color(SUEdgeRef edge, unsigned char& r, unsigned char& g, unsigned char& b, unsigned char& a) {
  r = 255; g = 255; b = 255; a = 255;
  SUColor col;
  if (SUEdgeGetColor(edge, &col) == SU_ERROR_NONE) {
    r = col.red; g = col.green; b = col.blue; a = col.alpha;
  }
}

void collect_line_segments(SUEntitiesRef entities, const SUTransformation* transform,
                           std::vector<LineSeg>& out) {
  size_t num_curves = 0;
  if (SUEntitiesGetNumCurves(entities, &num_curves) == SU_ERROR_NONE && num_curves > 0) {
    std::vector<SUCurveRef> curves(num_curves);
    size_t count = 0;
    if (SUEntitiesGetCurves(entities, num_curves, curves.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        size_t num_edges = 0;
        if (SUCurveGetNumEdges(curves[i], &num_edges) != SU_ERROR_NONE || num_edges == 0) continue;
        std::vector<SUEdgeRef> edges(num_edges);
        size_t edge_count = 0;
        if (SUCurveGetEdges(curves[i], num_edges, edges.data(), &edge_count) != SU_ERROR_NONE) continue;
        for (size_t e = 0; e < edge_count; e++) {
          if (!visible(SUEdgeToDrawingElement(edges[e]))) continue;
          SUVertexRef v0 = SU_INVALID, v1 = SU_INVALID;
          if (SUEdgeGetStartVertex(edges[e], &v0) != SU_ERROR_NONE || SUEdgeGetEndVertex(edges[e], &v1) != SU_ERROR_NONE) continue;
          if (!SUIsValid(v0) || !SUIsValid(v1)) continue;
          SUPoint3D p0, p1;
          if (SUVertexGetPosition(v0, &p0) != SU_ERROR_NONE || SUVertexGetPosition(v1, &p1) != SU_ERROR_NONE) continue;
          if (transform) { SUPoint3DTransform(transform, &p0); SUPoint3DTransform(transform, &p1); }
          LineSeg seg;
          seg.p0[0] = static_cast<float>(p0.x * INCH_TO_METER);
          seg.p0[1] = static_cast<float>(p0.y * INCH_TO_METER);
          seg.p0[2] = static_cast<float>(p0.z * INCH_TO_METER);
          seg.p1[0] = static_cast<float>(p1.x * INCH_TO_METER);
          seg.p1[1] = static_cast<float>(p1.y * INCH_TO_METER);
          seg.p1[2] = static_cast<float>(p1.z * INCH_TO_METER);
          get_edge_color(edges[e], seg.r, seg.g, seg.b, seg.a);
          out.push_back(seg);
        }
      }
    }
  }
  size_t num_edges = 0;
  if (SUEntitiesGetNumEdges(entities, true, &num_edges) == SU_ERROR_NONE && num_edges > 0) {
    std::vector<SUEdgeRef> edges(num_edges);
    size_t count = 0;
    if (SUEntitiesGetEdges(entities, true, num_edges, edges.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUEdgeToDrawingElement(edges[i]))) continue;
        SUVertexRef v0 = SU_INVALID, v1 = SU_INVALID;
        if (SUEdgeGetStartVertex(edges[i], &v0) != SU_ERROR_NONE || SUEdgeGetEndVertex(edges[i], &v1) != SU_ERROR_NONE) continue;
        if (!SUIsValid(v0) || !SUIsValid(v1)) continue;
        SUPoint3D p0, p1;
        if (SUVertexGetPosition(v0, &p0) != SU_ERROR_NONE || SUVertexGetPosition(v1, &p1) != SU_ERROR_NONE) continue;
        if (transform) { SUPoint3DTransform(transform, &p0); SUPoint3DTransform(transform, &p1); }
        LineSeg seg;
        seg.p0[0] = static_cast<float>(p0.x * INCH_TO_METER);
        seg.p0[1] = static_cast<float>(p0.y * INCH_TO_METER);
        seg.p0[2] = static_cast<float>(p0.z * INCH_TO_METER);
        seg.p1[0] = static_cast<float>(p1.x * INCH_TO_METER);
        seg.p1[1] = static_cast<float>(p1.y * INCH_TO_METER);
        seg.p1[2] = static_cast<float>(p1.z * INCH_TO_METER);
        get_edge_color(edges[i], seg.r, seg.g, seg.b, seg.a);
        out.push_back(seg);
      }
    }
  }
  size_t num_groups = 0;
  if (SUEntitiesGetNumGroups(entities, &num_groups) == SU_ERROR_NONE && num_groups > 0) {
    std::vector<SUGroupRef> groups(num_groups);
    size_t count = 0;
    if (SUEntitiesGetGroups(entities, num_groups, groups.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUGroupToDrawingElement(groups[i]))) continue;
        SUEntitiesRef child = SU_INVALID;
        if (SUGroupGetEntities(groups[i], &child) != SU_ERROR_NONE) continue;
        SUTransformation gt = identity_transform();
        if (SUGroupGetTransform(groups[i], &gt) != SU_ERROR_NONE) continue;
        SUTransformation combined = combine_transform(transform, &gt);
        collect_line_segments(child, &combined, out);
      }
    }
  }
  size_t num_instances = 0;
  if (SUEntitiesGetNumInstances(entities, &num_instances) == SU_ERROR_NONE && num_instances > 0) {
    std::vector<SUComponentInstanceRef> instances(num_instances);
    size_t count = 0;
    if (SUEntitiesGetInstances(entities, num_instances, instances.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUComponentInstanceToDrawingElement(instances[i]))) continue;
        SUComponentDefinitionRef def = SU_INVALID;
        if (SUComponentInstanceGetDefinition(instances[i], &def) != SU_ERROR_NONE) continue;
        SUEntitiesRef def_entities = SU_INVALID;
        if (SUComponentDefinitionGetEntities(def, &def_entities) != SU_ERROR_NONE) continue;
        SUTransformation it = identity_transform();
        if (SUComponentInstanceGetTransform(instances[i], &it) != SU_ERROR_NONE) continue;
        SUTransformation combined = combine_transform(transform, &it);
        collect_line_segments(def_entities, &combined, out);
      }
    }
  }
}

bool extract_texture_image(SUTextureWriterRef writer, long texture_id,
                          std::vector<unsigned char>& out_rgba, int& out_width, int& out_height) {
  SUImageRepRef image_rep = SU_INVALID;
  if (SUImageRepCreate(&image_rep) != SU_ERROR_NONE) return false;
  if (SUTextureWriterGetImageRep(writer, texture_id, &image_rep) != SU_ERROR_NONE) {
    SUImageRepRelease(&image_rep);
    return false;
  }
  size_t width = 0, height = 0;
  if (SUImageRepGetPixelDimensions(image_rep, &width, &height) != SU_ERROR_NONE) {
    SUImageRepRelease(&image_rep);
    return false;
  }
  if (width == 0 || height == 0) {
    SUImageRepRelease(&image_rep);
    return false;
  }
  SUImageRepConvertTo32BitsPerPixel(image_rep);
  size_t data_size = 0, bpp = 0;
  if (SUImageRepGetDataSize(image_rep, &data_size, &bpp) != SU_ERROR_NONE || data_size == 0) {
    SUImageRepRelease(&image_rep);
    return false;
  }
  size_t row_padding = 0;
  SUImageRepGetRowPadding(image_rep, &row_padding);
  size_t bpp_bytes = (bpp >= 32) ? 4 : (bpp >= 24) ? 3 : (bpp >= 8) ? 1 : 4;
  size_t stride = width * bpp_bytes + row_padding;
  std::vector<unsigned char> raw(data_size);
  if (SUImageRepGetData(image_rep, data_size, raw.data()) != SU_ERROR_NONE) {
    SUImageRepRelease(&image_rep);
    return false;
  }
  SUImageRepRelease(&image_rep);
  out_width = static_cast<int>(width);
  out_height = static_cast<int>(height);
  out_rgba.clear();
  out_rgba.reserve(width * height * 4);
  // SketchUp SUImageRep on Windows is typically BGRA; output RGBA for glTF.
  for (size_t y = 0; y < height; y++) {
    for (size_t x = 0; x < width; x++) {
      size_t src = y * stride + x * bpp_bytes;
      if (bpp_bytes >= 4) {
        out_rgba.push_back(raw[src + 2]);
        out_rgba.push_back(raw[src + 1]);
        out_rgba.push_back(raw[src]);
        out_rgba.push_back(raw[src + 3]);
      } else if (bpp_bytes >= 3) {
        out_rgba.push_back(raw[src + 2]);
        out_rgba.push_back(raw[src + 1]);
        out_rgba.push_back(raw[src]);
        out_rgba.push_back(255);
      } else {
        unsigned char v = (bpp_bytes >= 1) ? raw[src] : 255;
        out_rgba.push_back(v);
        out_rgba.push_back(v);
        out_rgba.push_back(v);
        out_rgba.push_back(255);
      }
    }
  }
  return true;
}

bool extract_image_rep_to_rgba(SUImageRepRef image_rep,
                               std::vector<unsigned char>& out_rgba, int& out_width, int& out_height) {
  size_t width = 0, height = 0;
  if (SUImageRepGetPixelDimensions(image_rep, &width, &height) != SU_ERROR_NONE)
    return false;
  if (width == 0 || height == 0) return false;
  SUImageRepConvertTo32BitsPerPixel(image_rep);
  size_t data_size = 0, bpp = 0;
  if (SUImageRepGetDataSize(image_rep, &data_size, &bpp) != SU_ERROR_NONE || data_size == 0)
    return false;
  size_t row_padding = 0;
  SUImageRepGetRowPadding(image_rep, &row_padding);
  size_t bpp_bytes = (bpp >= 32) ? 4 : (bpp >= 24) ? 3 : (bpp >= 8) ? 1 : 4;
  size_t stride = width * bpp_bytes + row_padding;
  std::vector<unsigned char> raw(data_size);
  if (SUImageRepGetData(image_rep, data_size, raw.data()) != SU_ERROR_NONE)
    return false;
  out_width = static_cast<int>(width);
  out_height = static_cast<int>(height);
  out_rgba.clear();
  out_rgba.reserve(width * height * 4);
  // BGRA -> RGBA (same as extract_texture_image)
  for (size_t y = 0; y < height; y++) {
    for (size_t x = 0; x < width; x++) {
      size_t src = y * stride + x * bpp_bytes;
      if (bpp_bytes >= 4) {
        out_rgba.push_back(raw[src + 2]);
        out_rgba.push_back(raw[src + 1]);
        out_rgba.push_back(raw[src]);
        out_rgba.push_back(raw[src + 3]);
      } else if (bpp_bytes >= 3) {
        out_rgba.push_back(raw[src + 2]);
        out_rgba.push_back(raw[src + 1]);
        out_rgba.push_back(raw[src]);
        out_rgba.push_back(255);
      } else {
        unsigned char v = (bpp_bytes >= 1) ? raw[src] : 255;
        out_rgba.push_back(v);
        out_rgba.push_back(v);
        out_rgba.push_back(v);
        out_rgba.push_back(255);
      }
    }
  }
  return true;
}

struct PlacedImageData {
  std::vector<unsigned char> rgba;
  int width = 0;
  int height = 0;
};

void collect_placed_images(
    SUEntitiesRef entities,
    const SUTransformation* transform,
    const std::vector<std::string>& layer_names,
    std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
    std::vector<MaterialKey>& material_order,
    std::vector<PlacedImageData>& placed_image_data, int inherited_layer) {
  size_t num_images = 0;
  if (SUEntitiesGetNumImages(entities, &num_images) != SU_ERROR_NONE || num_images == 0) {}
  else {
    std::vector<SUImageRef> images(num_images);
    size_t count = 0;
    if (SUEntitiesGetImages(entities, num_images, images.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        int layer_index = 0;
        SUDrawingElementRef draw = SUImageToDrawingElement(images[i]);
        if (!visible(draw)) continue;
        layer_index = get_layer_index_for_drawing_element(draw, layer_names);
        if (layer_index == 0) layer_index = inherited_layer;

        SUTransformation img_transform = identity_transform();
        if (SUImageGetTransform(images[i], &img_transform) != SU_ERROR_NONE) {}
        SUTransformation combined = combine_transform(transform, &img_transform);

        double w_in = 0, h_in = 0;
        if (SUImageGetDimensions(images[i], &w_in, &h_in) != SU_ERROR_NONE || w_in <= 0 || h_in <= 0)
          continue;
        SUImageRepRef image_rep = SU_INVALID;
        if (SUImageGetImageRep(images[i], &image_rep) != SU_ERROR_NONE || !SUIsValid(image_rep))
          continue;
        PlacedImageData data;
        if (!extract_image_rep_to_rgba(image_rep, data.rgba, data.width, data.height)) {
          SUImageRepRelease(&image_rep);
          continue;
        }
        SUImageRepRelease(&image_rep);
        placed_image_data.push_back(std::move(data));
        const long placed_tex_id = -2 - static_cast<long>(placed_image_data.size() - 1);

        MaterialKey mat_key;
        mat_key.texture_id = placed_tex_id;
        mat_key.color_r = mat_key.color_g = mat_key.color_b = mat_key.color_a = 255;
        LayerMaterialKey lmk;
        lmk.layer_index = layer_index;
        lmk.material_key = mat_key;
        GeometryChunk& chunk = chunks[lmk];
        if (chunk.positions.empty()) {
          chunk.material_index = -1;
          for (size_t k = 0; k < material_order.size(); k++)
            if (material_order[k] == mat_key) { chunk.material_index = static_cast<int>(k); break; }
          if (chunk.material_index < 0) {
            chunk.material_index = static_cast<int>(material_order.size());
            material_order.push_back(mat_key);
          }
        }

        const double hw = w_in * 0.5, hh = h_in * 0.5;
        SUPoint3D local[4] = {
          {-hw, -hh, 0}, {hw, -hh, 0}, {hw, hh, 0}, {-hw, hh, 0}
        };
        SUVector3D n_local = {0, 0, 1};
        float uvs[8] = {0, 1, 1, 1, 1, 0, 0, 0};
        const size_t base = chunk.positions.size() / 3;
        for (int v = 0; v < 4; v++) {
          SUPoint3D p = local[v];
          SUPoint3DTransform(&combined, &p);
          chunk.positions.push_back(static_cast<float>(p.x * INCH_TO_METER));
          chunk.positions.push_back(static_cast<float>(p.y * INCH_TO_METER));
          chunk.positions.push_back(static_cast<float>(p.z * INCH_TO_METER));
          SUVector3D n = n_local;
          SUVector3DTransform(&combined, &n);
          double len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
          if (len > 0.0) { n.x /= len; n.y /= len; n.z /= len; }
          chunk.normals.push_back(static_cast<float>(n.x));
          chunk.normals.push_back(static_cast<float>(n.y));
          chunk.normals.push_back(static_cast<float>(n.z));
          chunk.uvs.push_back(uvs[v * 2]);
          chunk.uvs.push_back(uvs[v * 2 + 1]);
        }
        chunk.indices.push_back(static_cast<unsigned int>(base + 0));
        chunk.indices.push_back(static_cast<unsigned int>(base + 1));
        chunk.indices.push_back(static_cast<unsigned int>(base + 2));
        chunk.indices.push_back(static_cast<unsigned int>(base + 0));
        chunk.indices.push_back(static_cast<unsigned int>(base + 2));
        chunk.indices.push_back(static_cast<unsigned int>(base + 3));
      }
    }
  }
  size_t num_groups = 0;
  if (SUEntitiesGetNumGroups(entities, &num_groups) == SU_ERROR_NONE && num_groups > 0) {
    std::vector<SUGroupRef> groups(num_groups);
    size_t count = 0;
    if (SUEntitiesGetGroups(entities, num_groups, groups.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUGroupToDrawingElement(groups[i]))) continue;
        SUEntitiesRef child = SU_INVALID;
        if (SUGroupGetEntities(groups[i], &child) != SU_ERROR_NONE) continue;
        SUTransformation gt = identity_transform();
        if (SUGroupGetTransform(groups[i], &gt) != SU_ERROR_NONE) continue;
        SUTransformation combined = combine_transform(transform, &gt);
        const int tag = get_layer_index_for_drawing_element(SUGroupToDrawingElement(groups[i]), layer_names);
        collect_placed_images(child, &combined, layer_names, chunks, material_order,
                              placed_image_data, tag == 0 ? inherited_layer : tag);
      }
    }
  }
  size_t num_instances = 0;
  if (SUEntitiesGetNumInstances(entities, &num_instances) == SU_ERROR_NONE && num_instances > 0) {
    std::vector<SUComponentInstanceRef> instances(num_instances);
    size_t count = 0;
    if (SUEntitiesGetInstances(entities, num_instances, instances.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUComponentInstanceToDrawingElement(instances[i]))) continue;
        SUComponentDefinitionRef def = SU_INVALID;
        if (SUComponentInstanceGetDefinition(instances[i], &def) != SU_ERROR_NONE) continue;
        SUEntitiesRef def_entities = SU_INVALID;
        if (SUComponentDefinitionGetEntities(def, &def_entities) != SU_ERROR_NONE) continue;
        SUTransformation it = identity_transform();
        if (SUComponentInstanceGetTransform(instances[i], &it) != SU_ERROR_NONE) continue;
        SUTransformation combined = combine_transform(transform, &it);
        const int tag = get_layer_index_for_drawing_element(SUComponentInstanceToDrawingElement(instances[i]), layer_names);
        collect_placed_images(def_entities, &combined, layer_names, chunks, material_order,
                              placed_image_data, tag == 0 ? inherited_layer : tag);
      }
    }
  }
}

bool convert_skp_to_glb(const char* input_path, const char* output_path) {
  SUInitialize();

  SUModelRef model = SU_INVALID;
  SUModelLoadStatus status;
  SUResult res = SUModelCreateFromFileWithStatus(&model, input_path, &status);
  if (res != SU_ERROR_NONE) {
    fprintf(stderr, "SUModelCreateFromFileWithStatus failed: %d\n", (int)res);
    SUTerminate();
    return false;
  }

  SUTextureWriterRef texture_writer = SU_INVALID;
  if (SUTextureWriterCreate(&texture_writer) != SU_ERROR_NONE) {
    fprintf(stderr, "SUTextureWriterCreate failed\n");
    SUModelRelease(&model);
    SUTerminate();
    return false;
  }

  SUEntitiesRef entities = SU_INVALID;
  res = SUModelGetEntities(model, &entities);
  if (res != SU_ERROR_NONE) {
    fprintf(stderr, "SUModelGetEntities failed: %d\n", (int)res);
    SUTextureWriterRelease(&texture_writer);
    SUModelRelease(&model);
    SUTerminate();
    return false;
  }

  std::vector<SULayerRef> layer_refs;
  std::vector<std::string> layer_names;
  size_t num_layers = 0;
  if (SUModelGetNumLayers(model, &num_layers) == SU_ERROR_NONE && num_layers > 0) {
    layer_refs.resize(num_layers);
    size_t count = 0;
    if (SUModelGetLayers(model, num_layers, layer_refs.data(), &count) == SU_ERROR_NONE) {
      layer_refs.resize(count);
      layer_names.resize(count, "Layer");
      for (size_t i = 0; i < count; i++) {
        SUStringRef str = SU_INVALID;
        if (SUStringCreate(&str) == SU_ERROR_NONE) {
          if (SULayerGetName(layer_refs[i], &str) == SU_ERROR_NONE) {
            size_t len = 0;
            SUStringGetUTF8Length(str, &len);
            if (len > 0) {
              layer_names[i].resize(len + 1);
              SUStringGetUTF8(str, len + 1, &layer_names[i][0], &len);
              layer_names[i].resize(len);
            }
          }
          SUStringRelease(&str);
        }
      }
    }
  }
  if (layer_names.empty()) {
    layer_names.push_back("Default");
  }

  std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash> chunks;
  std::vector<MaterialKey> material_order;
  std::map<long, int> texture_id_to_image_index;

  const SUTransformation root = identity_transform();
  process_entities(entities, texture_writer, &root, chunks, material_order,
                   layer_names, 0, {});

  std::vector<PlacedImageData> placed_image_data;
  collect_placed_images(entities, &root, layer_names, chunks, material_order, placed_image_data, 0);

  std::vector<LineSeg> line_segments;
  collect_line_segments(entities, &root, line_segments);

  // Use the IDs returned for exported faces. The SDK count is not an ID bound.
  std::set<long> referenced_texture_ids;
  for (const MaterialKey& key : material_order) {
    if (key.texture_id >= 0)
      referenced_texture_ids.insert(key.texture_id);
  }

  tinygltf::TinyGLTF writer;
  tinygltf::Model gltf;
  gltf.asset.version = "2.0";
  gltf.asset.generator = "drawdown-skp2glb";

  std::vector<unsigned char> bin;
  std::vector<tinygltf::BufferView> bufferViews;
  std::vector<tinygltf::Accessor> accessors;
  std::vector<tinygltf::Material> materials;
  std::vector<tinygltf::Texture> textures;
  std::vector<tinygltf::Image> images;
  tinygltf::Sampler sampler;
  sampler.magFilter = TINYGLTF_TEXTURE_FILTER_LINEAR;
  sampler.minFilter = TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR;
  sampler.wrapS = TINYGLTF_TEXTURE_WRAP_REPEAT;
  sampler.wrapT = TINYGLTF_TEXTURE_WRAP_REPEAT;
  gltf.samplers.push_back(sampler);

  int image_index = 0;
  std::vector<bool> texture_has_alpha;
  for (long tid : referenced_texture_ids) {
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
    if (!extract_texture_image(texture_writer, tid, rgba, w, h)) continue;
    texture_id_to_image_index[tid] = image_index;

    bool has_alpha = false;
    for (size_t i = 3; i < rgba.size(); i += 4)
      if (rgba[i] < 255) { has_alpha = true; break; }
    texture_has_alpha.push_back(has_alpha);

    tinygltf::Image img;
    img.width = w;
    img.height = h;
    img.component = 4;
    img.bits = 8;
    img.pixel_type = TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    img.image = std::move(rgba);
    img.mimeType = "image/png";
    img.name = "tex_" + std::to_string(tid);
    images.push_back(std::move(img));

    tinygltf::Texture tex;
    tex.sampler = 0;
    tex.source = image_index;
    textures.push_back(tex);
    image_index++;
  }

  std::vector<int> placed_image_gltf_indices(placed_image_data.size(), -1);
  for (size_t i = 0; i < placed_image_data.size(); i++) {
    const PlacedImageData& data = placed_image_data[i];
    placed_image_gltf_indices[i] = static_cast<int>(image_index);
    bool has_alpha = false;
    for (size_t j = 3; j < data.rgba.size(); j += 4)
      if (data.rgba[j] < 255) { has_alpha = true; break; }
    texture_has_alpha.push_back(has_alpha);
    tinygltf::Image img;
    img.width = data.width;
    img.height = data.height;
    img.component = 4;
    img.bits = 8;
    img.pixel_type = TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    img.image = data.rgba;
    img.mimeType = "image/png";
    img.name = "placed_image_" + std::to_string(static_cast<int>(i));
    images.push_back(std::move(img));
    tinygltf::Texture tex;
    tex.sampler = 0;
    tex.source = static_cast<int>(image_index);
    textures.push_back(tex);
    image_index++;
  }

  for (const MaterialKey& key : material_order) {
    tinygltf::Material mat;
    mat.name = (key.texture_id >= 0) ? ("mat_tex_" + std::to_string(key.texture_id)) : "mat_color";
    mat.pbrMetallicRoughness.baseColorFactor.resize(4);
    bool has_texture = false;
    int texture_image_index = -1;
    if (key.texture_id >= 0) {
      auto it = texture_id_to_image_index.find(key.texture_id);
      if (it != texture_id_to_image_index.end()) {
        mat.pbrMetallicRoughness.baseColorTexture.index = it->second;
        mat.pbrMetallicRoughness.baseColorTexture.texCoord = 0;
        has_texture = true;
        texture_image_index = it->second;
      }
    } else if (key.texture_id <= -2) {
      const int idx = static_cast<int>(-(key.texture_id + 2));
      if (idx >= 0 && idx < static_cast<int>(placed_image_gltf_indices.size())) {
        texture_image_index = placed_image_gltf_indices[idx];
        mat.pbrMetallicRoughness.baseColorTexture.index = placed_image_gltf_indices[idx];
        mat.pbrMetallicRoughness.baseColorTexture.texCoord = 0;
        has_texture = true;
      }
    }
    if (has_texture) {
      mat.pbrMetallicRoughness.baseColorFactor[0] = 1.0;
      mat.pbrMetallicRoughness.baseColorFactor[1] = 1.0;
      mat.pbrMetallicRoughness.baseColorFactor[2] = 1.0;
      mat.pbrMetallicRoughness.baseColorFactor[3] = key.color_a / 255.0;
    } else {
      if (key.texture_id >= 0)
        std::fprintf(stderr, "skp2glb: material mat_tex_%ld has no texture; using color fallback\n", (long)key.texture_id);
#ifdef _DEBUG
      if (key.texture_id >= 0) {
        mat.pbrMetallicRoughness.baseColorFactor[0] = srgb_to_linear(255);
        mat.pbrMetallicRoughness.baseColorFactor[1] = srgb_to_linear(0);
        mat.pbrMetallicRoughness.baseColorFactor[2] = srgb_to_linear(255);
        mat.pbrMetallicRoughness.baseColorFactor[3] = 1.0;
      } else
#endif
      {
        mat.pbrMetallicRoughness.baseColorFactor[0] = srgb_to_linear(key.color_r);
        mat.pbrMetallicRoughness.baseColorFactor[1] = srgb_to_linear(key.color_g);
        mat.pbrMetallicRoughness.baseColorFactor[2] = srgb_to_linear(key.color_b);
        mat.pbrMetallicRoughness.baseColorFactor[3] = key.color_a / 255.0;
      }
    }
    mat.pbrMetallicRoughness.metallicFactor = 0.0;
    mat.pbrMetallicRoughness.roughnessFactor = 0.9;
    mat.doubleSided = key.texture_id <= -2;
    if (key.color_a < 255)
      mat.alphaMode = "BLEND";
    else if (has_texture && texture_image_index >= 0 &&
             texture_image_index < static_cast<int>(texture_has_alpha.size()) &&
             texture_has_alpha[texture_image_index])
      mat.alphaMode = "BLEND";
    materials.push_back(std::move(mat));
  }

  // Line materials: one per unique edge color
  const int line_materials_base = static_cast<int>(materials.size());
  std::vector<std::array<unsigned char, 4>> line_unique_colors;
  std::vector<int> segment_color_index;
  if (!line_segments.empty()) {
    for (const LineSeg& seg : line_segments) {
      std::array<unsigned char, 4> c = { seg.r, seg.g, seg.b, seg.a };
      int idx = -1;
      for (size_t k = 0; k < line_unique_colors.size(); k++)
        if (line_unique_colors[k] == c) { idx = static_cast<int>(k); break; }
      if (idx < 0) {
        idx = static_cast<int>(line_unique_colors.size());
        line_unique_colors.push_back(c);
      }
      segment_color_index.push_back(idx);
    }
    for (const auto& c : line_unique_colors) {
      tinygltf::Material line_mat;
      line_mat.name = "LineMaterial";
      line_mat.pbrMetallicRoughness.baseColorFactor.resize(4);
      line_mat.pbrMetallicRoughness.baseColorFactor[0] = srgb_to_linear(c[0]);
      line_mat.pbrMetallicRoughness.baseColorFactor[1] = srgb_to_linear(c[1]);
      line_mat.pbrMetallicRoughness.baseColorFactor[2] = srgb_to_linear(c[2]);
      line_mat.pbrMetallicRoughness.baseColorFactor[3] = c[3] / 255.0;
      line_mat.pbrMetallicRoughness.metallicFactor = 0.0;
      line_mat.pbrMetallicRoughness.roughnessFactor = 1.0;
      materials.push_back(std::move(line_mat));
    }
  }

  std::set<int> layer_indices;
  for (const auto& kv : chunks)
    if (!kv.second.positions.empty())
      layer_indices.insert(kv.first.layer_index);

  tinygltf::Scene scene;
  size_t buf_offset = 0;
  int node_index = 0;
  for (int layer_index : layer_indices) {
    tinygltf::Mesh mesh;
    for (const MaterialKey& key : material_order) {
      LayerMaterialKey lmk;
      lmk.layer_index = layer_index;
      lmk.material_key = key;
      auto it = chunks.find(lmk);
      if (it == chunks.end() || it->second.positions.empty()) continue;
      const GeometryChunk& c = it->second;

    size_t pos_len = c.positions.size() * sizeof(float);
    size_t norm_len = c.normals.size() * sizeof(float);
    size_t uv_len = c.uvs.size() * sizeof(float);
    size_t idx_len = c.indices.size() * sizeof(unsigned int);

    size_t pos_off = buf_offset;
    buf_offset += pos_len;
    size_t norm_off = buf_offset;
    buf_offset += norm_len;
    size_t uv_off = buf_offset;
    buf_offset += uv_len;
    size_t idx_off = buf_offset;
    buf_offset += idx_len;

    bin.resize(buf_offset);
    memcpy(bin.data() + pos_off, c.positions.data(), pos_len);
    memcpy(bin.data() + norm_off, c.normals.data(), norm_len);
    memcpy(bin.data() + uv_off, c.uvs.data(), uv_len);
    memcpy(bin.data() + idx_off, c.indices.data(), idx_len);

    int iPos = static_cast<int>(bufferViews.size());
    tinygltf::BufferView bvPos;
    bvPos.buffer = 0;
    bvPos.byteOffset = pos_off;
    bvPos.byteLength = pos_len;
    bvPos.target = TINYGLTF_TARGET_ARRAY_BUFFER;
    bufferViews.push_back(bvPos);

    int iNorm = static_cast<int>(bufferViews.size());
    tinygltf::BufferView bvNorm;
    bvNorm.buffer = 0;
    bvNorm.byteOffset = norm_off;
    bvNorm.byteLength = norm_len;
    bvNorm.target = TINYGLTF_TARGET_ARRAY_BUFFER;
    bufferViews.push_back(bvNorm);

    int iUV = static_cast<int>(bufferViews.size());
    tinygltf::BufferView bvUV;
    bvUV.buffer = 0;
    bvUV.byteOffset = uv_off;
    bvUV.byteLength = uv_len;
    bvUV.target = TINYGLTF_TARGET_ARRAY_BUFFER;
    bufferViews.push_back(bvUV);

    int iIdx = static_cast<int>(bufferViews.size());
    tinygltf::BufferView bvIdx;
    bvIdx.buffer = 0;
    bvIdx.byteOffset = idx_off;
    bvIdx.byteLength = idx_len;
    bvIdx.target = TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER;
    bufferViews.push_back(bvIdx);

    int accPos = static_cast<int>(accessors.size());
    tinygltf::Accessor accPos_;
    accPos_.bufferView = iPos;
    accPos_.byteOffset = 0;
    accPos_.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accPos_.type = TINYGLTF_TYPE_VEC3;
    accPos_.count = static_cast<int>(c.positions.size() / 3);
    accessors.push_back(accPos_);

    int accNorm = static_cast<int>(accessors.size());
    tinygltf::Accessor accNorm_;
    accNorm_.bufferView = iNorm;
    accNorm_.byteOffset = 0;
    accNorm_.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accNorm_.type = TINYGLTF_TYPE_VEC3;
    accNorm_.count = static_cast<int>(c.normals.size() / 3);
    accessors.push_back(accNorm_);

    int accUV = static_cast<int>(accessors.size());
    tinygltf::Accessor accUV_;
    accUV_.bufferView = iUV;
    accUV_.byteOffset = 0;
    accUV_.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accUV_.type = TINYGLTF_TYPE_VEC2;
    accUV_.count = static_cast<int>(c.uvs.size() / 2);
    accessors.push_back(accUV_);

    int accIdx = static_cast<int>(accessors.size());
    tinygltf::Accessor accIdx_;
    accIdx_.bufferView = iIdx;
    accIdx_.byteOffset = 0;
    accIdx_.componentType = TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT;
    accIdx_.type = TINYGLTF_TYPE_SCALAR;
    accIdx_.count = static_cast<int>(c.indices.size());
    accessors.push_back(accIdx_);

    tinygltf::Primitive prim;
    prim.attributes["POSITION"] = accPos;
    prim.attributes["NORMAL"] = accNorm;
    prim.attributes["TEXCOORD_0"] = accUV;
    prim.indices = accIdx;
    prim.mode = TINYGLTF_MODE_TRIANGLES;
    prim.material = c.material_index;
    mesh.primitives.push_back(prim);
    }
    if (mesh.primitives.empty()) continue;

    gltf.meshes.push_back(mesh);
    tinygltf::Node node;
    node.mesh = static_cast<int>(gltf.meshes.size() - 1);
    node.name = "Layer: " + (layer_index < static_cast<int>(layer_names.size()) ? layer_names[layer_index] : "Layer " + std::to_string(layer_index));
    gltf.nodes.push_back(node);
    scene.nodes.push_back(node_index++);
  }

  if (!line_segments.empty() && !line_unique_colors.empty()) {
    std::vector<float> line_positions;
    line_positions.reserve(line_segments.size() * 6);
    for (const LineSeg& seg : line_segments) {
      line_positions.push_back(seg.p0[0]);
      line_positions.push_back(seg.p0[1]);
      line_positions.push_back(seg.p0[2]);
      line_positions.push_back(seg.p1[0]);
      line_positions.push_back(seg.p1[1]);
      line_positions.push_back(seg.p1[2]);
    }
    const size_t line_vertex_count = line_segments.size() * 2;
    const size_t line_pos_len = line_positions.size() * sizeof(float);
    const size_t line_pos_off = buf_offset;
    buf_offset += line_pos_len;

    std::vector<std::vector<unsigned int>> line_indices_per_color(line_unique_colors.size());
    for (size_t i = 0; i < line_segments.size(); i++) {
      int c = segment_color_index[i];
      line_indices_per_color[c].push_back(static_cast<unsigned int>(i * 2));
      line_indices_per_color[c].push_back(static_cast<unsigned int>(i * 2 + 1));
    }

    std::vector<size_t> line_idx_offs(line_unique_colors.size());
    std::vector<size_t> line_idx_lens(line_unique_colors.size());
    for (size_t c = 0; c < line_unique_colors.size(); c++) {
      line_idx_lens[c] = line_indices_per_color[c].size() * sizeof(unsigned int);
      line_idx_offs[c] = buf_offset;
      buf_offset += line_idx_lens[c];
    }

    bin.resize(buf_offset);
    memcpy(bin.data() + line_pos_off, line_positions.data(), line_pos_len);
    for (size_t c = 0; c < line_unique_colors.size(); c++)
      memcpy(bin.data() + line_idx_offs[c], line_indices_per_color[c].data(), line_idx_lens[c]);

    const int iLinePos = static_cast<int>(bufferViews.size());
    tinygltf::BufferView bvLinePos;
    bvLinePos.buffer = 0;
    bvLinePos.byteOffset = static_cast<int>(line_pos_off);
    bvLinePos.byteLength = static_cast<int>(line_pos_len);
    bvLinePos.target = TINYGLTF_TARGET_ARRAY_BUFFER;
    bufferViews.push_back(bvLinePos);

    const int accLinePos = static_cast<int>(accessors.size());
    tinygltf::Accessor accLinePos_;
    accLinePos_.bufferView = iLinePos;
    accLinePos_.byteOffset = 0;
    accLinePos_.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accLinePos_.type = TINYGLTF_TYPE_VEC3;
    accLinePos_.count = static_cast<int>(line_vertex_count);
    accessors.push_back(accLinePos_);

    tinygltf::Mesh line_mesh;
    for (size_t c = 0; c < line_unique_colors.size(); c++) {
      const int iLineIdx = static_cast<int>(bufferViews.size());
      tinygltf::BufferView bvLineIdx;
      bvLineIdx.buffer = 0;
      bvLineIdx.byteOffset = static_cast<int>(line_idx_offs[c]);
      bvLineIdx.byteLength = static_cast<int>(line_idx_lens[c]);
      bvLineIdx.target = TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER;
      bufferViews.push_back(bvLineIdx);

      const int accLineIdx = static_cast<int>(accessors.size());
      tinygltf::Accessor accLineIdx_;
      accLineIdx_.bufferView = iLineIdx;
      accLineIdx_.byteOffset = 0;
      accLineIdx_.componentType = TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT;
      accLineIdx_.type = TINYGLTF_TYPE_SCALAR;
      accLineIdx_.count = static_cast<int>(line_indices_per_color[c].size());
      accessors.push_back(accLineIdx_);

      tinygltf::Primitive line_prim;
      line_prim.attributes["POSITION"] = accLinePos;
      line_prim.indices = accLineIdx;
      line_prim.mode = TINYGLTF_MODE_LINE;
      line_prim.material = line_materials_base + static_cast<int>(c);
      line_mesh.primitives.push_back(line_prim);
    }
    gltf.meshes.push_back(line_mesh);

    tinygltf::Node line_node;
    line_node.mesh = static_cast<int>(gltf.meshes.size() - 1);
    line_node.name = "ContourLines";
    gltf.nodes.push_back(line_node);
    scene.nodes.push_back(node_index++);
  }

  SUTextureWriterRelease(&texture_writer);
  SUModelRelease(&model);
  SUTerminate();

  if (scene.nodes.empty()) {
    fprintf(stderr, "No geometry extracted from model.\n");
    return false;
  }

  tinygltf::Buffer buf;
  buf.data = std::move(bin);
  gltf.buffers.push_back(buf);
  gltf.bufferViews = std::move(bufferViews);
  gltf.accessors = std::move(accessors);
  gltf.materials = std::move(materials);
  gltf.textures = std::move(textures);
  gltf.images = std::move(images);
  gltf.scenes.push_back(scene);
  gltf.defaultScene = 0;

  std::string outPath(output_path);
  bool ok = writer.WriteGltfSceneToFile(&gltf, outPath, true, true, false, true);
  if (!ok) {
    fprintf(stderr, "WriteGltfSceneToFile failed\n");
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
  wchar_t exePath[MAX_PATH];
  if (GetModuleFileNameW(NULL, exePath, MAX_PATH)) {
    std::wstring path(exePath);
    size_t last = path.find_last_of(L"\\/");
    if (last != std::wstring::npos) {
      path = path.substr(0, last);
      SetDllDirectoryW(path.c_str());
    }
  }
#endif

  if (argc != 3) {
    fprintf(stderr, "Usage: skp2glb <input.skp> <output.glb>\n");
    return 1;
  }
  const char* input = argv[1];
  const char* output = argv[2];

  if (!convert_skp_to_glb(input, output)) {
    return 1;
  }
  return 0;
}
