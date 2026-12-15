/**
 * skp2glb - Convert SketchUp .skp to glTF binary (.glb) using Trimble SketchUp C API.
 * Exports geometry, materials (colors + textures), UVs, and layer structure.
 * Usage: skp2glb.exe <input.skp> <output.glb>
 *
 * Requires SketchUp Desktop SDK (Windows). Set SKETCHUP_SDK_ROOT to SDK root when building.
 */

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <cstring>
#include <cmath>
#include <array>
#include <vector>
#include <string>
#include <map>
#include <set>
#include <unordered_map>
#include <type_traits>
#include <tuple>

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
  SUMaterialRef pbr = SU_INVALID;
  bool operator==(const MaterialKey& o) const {
    return pbr.ptr == o.pbr.ptr && texture_id == o.texture_id && color_r == o.color_r &&
           color_g == o.color_g && color_b == o.color_b && color_a == o.color_a;
  }
};

struct MaterialKeyHash {
  size_t operator()(const MaterialKey& k) const {
    size_t h = static_cast<size_t>(k.texture_id + 1);
    h ^= static_cast<uint32_t>(k.color_r) | (static_cast<uint32_t>(k.color_g) << 8) |
         (static_cast<uint32_t>(k.color_b) << 16) | (static_cast<uint32_t>(k.color_a) << 24);
    return h;
  }
};

static int shadow_flags(SUDrawingElementRef element) {
  bool casts = true, receives = true;
  SUDrawingElementGetCastsShadows(element, &casts);
  SUDrawingElementGetReceivesShadows(element, &receives);
  return (casts ? 1 : 0) | (receives ? 2 : 0);
}

struct LayerMaterialKey {
  int layer_index;
  int owner = 0;
  int shadows = 3;
  std::string hidden;
  MaterialKey material_key;
  bool operator==(const LayerMaterialKey& o) const {
    return owner == o.owner && layer_index == o.layer_index && shadows == o.shadows &&
           hidden == o.hidden && material_key == o.material_key;
  }
};

struct LayerMaterialKeyHash {
  size_t operator()(const LayerMaterialKey& k) const {
    return MaterialKeyHash()(k.material_key) ^ (static_cast<size_t>(k.layer_index) << 20) ^ static_cast<size_t>(k.owner) ^ std::hash<std::string>{}(k.hidden) ^ static_cast<size_t>(k.shadows);
  }
};

static void position_bounds(tinygltf::Accessor& accessor, const std::vector<float>& points) {
  accessor.minValues.assign(points.begin(), points.begin() + 3);
  accessor.maxValues = accessor.minValues;
  for (size_t i = 3; i < points.size(); ++i) {
    const auto axis = i % 3;
    accessor.minValues[axis] = std::min(accessor.minValues[axis], double(points[i]));
    accessor.maxValues[axis] = std::max(accessor.maxValues[axis], double(points[i]));
  }
}

struct GeometryChunk {
  std::vector<float> positions;
  std::vector<float> normals;
  std::vector<float> uvs;
  std::vector<unsigned int> indices;
  int material_index;
};

struct LineSeg {
  int owner = 0;
  int layer = 0;
  std::string hidden;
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

static std::set<std::string> requested_tags;
static std::set<std::string> scene_visible_tags;

static bool tag_visible(SULayerRef layer) {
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

struct SavedVisibility {
  SUSceneRef scene;
  bool objects;
  bool geometry;
};
static std::vector<SavedVisibility> saved_visibility;

static std::string hidden_states(SUDrawingElementRef element, bool object) {
  bool hidden = false;
  SUDrawingElementGetHidden(element, &hidden);
  std::string result(1, hidden ? '1' : '0');
  for (const auto& state : saved_visibility) {
    bool value = hidden;
    if (object ? state.objects : state.geometry)
      SUSceneGetDrawingElementHidden(state.scene, element, &value);
    result.push_back(value ? '1' : '0');
  }
  return result;
}

static bool visible(SUDrawingElementRef element, bool object = false) {
  if (hidden_states(element, object).find('0') == std::string::npos) return false;
  SULayerRef layer = SU_INVALID;
  if (SUDrawingElementGetLayer(element, &layer) != SU_ERROR_NONE) return true;
  if (tag_visible(layer)) return true;
  const auto name = get_layer_name(layer);
  return requested_tags.count(name) != 0 || scene_visible_tags.count(name) != 0;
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
  SUMaterialWorkflow workflow;
  if (SUMaterialGetWorkflow(material, &workflow) == SU_ERROR_NONE &&
      workflow == SUMaterialWorkflow_PBRMetallicRoughness) key.pbr = material;
  if (SUIsValid(key.pbr) && key.texture_id < 0) {
    SUTextureRef map = SU_INVALID;
    const auto find_map = [&](auto enabled, auto get) {
      bool on = false;
      return enabled(material, &on) == SU_ERROR_NONE && on &&
             get(material, &map) == SU_ERROR_NONE && SUIsValid(map);
    };
    if (find_map(SUMaterialIsNormalEnabled, SUMaterialGetNormalTexture) ||
        find_map(SUMaterialIsRoughnessEnabled, SUMaterialGetRoughnessTexture) ||
        find_map(SUMaterialIsMetalnessEnabled, SUMaterialGetMetallicTexture) ||
        find_map(SUMaterialIsAOEnabled, SUMaterialGetAOTexture)) {
      uv.resize(vertex_count);
      size_t count = 0, width = 0, height = 0;
      double scale_u, scale_v;
      const auto result = front ? SUMeshHelperGetFrontSTQCoords(mesh, vertex_count, uv.data(), &count)
                                : SUMeshHelperGetBackSTQCoords(mesh, vertex_count, uv.data(), &count);
      if (result == SU_ERROR_NONE && count == vertex_count &&
          SUTextureGetDimensions(map, &width, &height, &scale_u, &scale_v) == SU_ERROR_NONE) {
        for (auto& point : uv) { point.x *= scale_u; point.y *= scale_v; }
        has_uv = true;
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
    int layer_index, InheritedPaint paint, int owner, const std::string& hidden) {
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
  lmk.owner = owner;
  lmk.hidden = hidden;
  lmk.shadows = shadow_flags(SUFaceToDrawingElement(face));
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
  back_lmk.owner = owner;
  back_lmk.hidden = hidden;
  back_lmk.shadows = lmk.shadows;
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

using ExportValue = tinygltf::Value;
struct ModelObject {
  std::string name;
  int parent;
  std::string tag;
  SUTransformation transform;
  std::string hidden;
  std::string path;
};
struct ModelStructure {
  std::vector<ModelObject> objects{{"Model", -1, "", identity_transform(), "", ""}};
  ExportValue::Array sections;
  ExportValue::Array annotations;

  int add_object(int parent, std::string name, std::string tag, SUTransformation transform, std::string hidden, SUEntityRef entity) {
    int64_t persistent_id = 0;
    SUEntityGetPersistentID(entity, &persistent_id);
    auto path = objects[parent].path + "/" + std::to_string(persistent_id);
    const auto id = static_cast<int>(objects.size());
    objects.push_back({std::move(name), parent, std::move(tag), transform, std::move(hidden), std::move(path)});
    return id;
  }
};

template <typename Ref>
static std::string display_name(Ref ref, SUResult (*getter)(Ref, SUStringRef*),
                                const char* fallback) {
  SUStringRef value = SU_INVALID;
  if (SUStringCreate(&value) != SU_ERROR_NONE) return fallback;
  size_t size = 0;
  std::string result = fallback;
  if (getter(ref, &value) == SU_ERROR_NONE &&
      SUStringGetUTF8Length(value, &size) == SU_ERROR_NONE && size) {
    std::vector<char> buffer(size + 1);
    if (SUStringGetUTF8(value, buffer.size(), buffer.data(), &size) == SU_ERROR_NONE)
      result = buffer.data();
  }
  SUStringRelease(&value);
  return result;
}

static ExportValue export_point(SUPoint3D p, const SUTransformation* transform) {
  if (transform) SUPoint3DTransform(transform, &p);
  return ExportValue(ExportValue::Array{ExportValue(p.x * INCH_TO_METER),
      ExportValue(p.y * INCH_TO_METER), ExportValue(p.z * INCH_TO_METER)});
}

static void collect_context_details(SUEntitiesRef entities, const SUTransformation* transform,
                                    ModelStructure& structure, int owner) {
  size_t count = 0, got = 0;
  if (SUEntitiesGetNumSectionPlanes(entities, &count) == SU_ERROR_NONE && count) {
    std::vector<SUSectionPlaneRef> refs(count);
    if (SUEntitiesGetSectionPlanes(entities, count, refs.data(), &got) == SU_ERROR_NONE) {
      for (size_t i = 0; i < got; ++i) {
        SUPlane3D plane;
        if (SUSectionPlaneGetPlane(refs[i], &plane) != SU_ERROR_NONE) continue;
        if (transform && SUPlane3DTransform(transform, &plane) != SU_ERROR_NONE) continue;
        bool active = false;
        SUSectionPlaneIsActive(refs[i], &active);
        int64_t id = 0;
        SUEntityGetPersistentID(SUSectionPlaneToEntity(refs[i]), &id);
        structure.sections.emplace_back(ExportValue::Object{
            {"name", ExportValue(display_name(refs[i], SUSectionPlaneGetName, "Section"))},
            {"owner", ExportValue(owner)}, {"active", ExportValue(active)},
            {"id", ExportValue(std::to_string(id))},
            {"plane", ExportValue(ExportValue::Array{ExportValue(plane.a), ExportValue(plane.b),
              ExportValue(plane.c), ExportValue(plane.d * INCH_TO_METER)})}});
      }
    }
  }
  if (SUEntitiesGetNumGuidePoints(entities, &count) == SU_ERROR_NONE && count) {
    std::vector<SUGuidePointRef> refs(count);
    if (SUEntitiesGetGuidePoints(entities, count, refs.data(), &got) == SU_ERROR_NONE) {
      for (size_t i = 0; i < got; ++i) {
        SUPoint3D point;
        if (!visible(SUGuidePointToDrawingElement(refs[i])) ||
            SUGuidePointGetPosition(refs[i], &point) != SU_ERROR_NONE) continue;
        structure.annotations.emplace_back(ExportValue::Object{
            {"text", ExportValue(std::string("×"))}, {"guide", ExportValue(true)},
            {"position", export_point(point, transform)}, {"owner", ExportValue(owner)}});
      }
    }
  }
  if (SUEntitiesGetNumGuideLines(entities, &count) == SU_ERROR_NONE && count) {
    std::vector<SUGuideLineRef> refs(count);
    if (SUEntitiesGetGuideLines(entities, count, refs.data(), &got) == SU_ERROR_NONE) {
      for (size_t i = 0; i < got; ++i) {
        SUPoint3D point;
        SUVector3D direction;
        bool infinite;
        if (!visible(SUGuideLineToDrawingElement(refs[i])) ||
            SUGuideLineGetData(refs[i], &point, &direction, &infinite) != SU_ERROR_NONE) continue;
        SUPoint3D end{point.x + direction.x, point.y + direction.y, point.z + direction.z};
        structure.annotations.emplace_back(ExportValue::Object{
            {"guide", ExportValue(true)}, {"infinite", ExportValue(infinite)}, {"owner", ExportValue(owner)},
            {"line", ExportValue(ExportValue::Array{export_point(point, transform), export_point(end, transform)})}});
      }
    }
  }
  if (SUEntitiesGetNumDimensions(entities, &count) == SU_ERROR_NONE && count) {
    std::vector<SUDimensionRef> refs(count);
    if (SUEntitiesGetDimensions(entities, count, refs.data(), &got) == SU_ERROR_NONE) {
      for (size_t i = 0; i < got; ++i) {
        const auto dimension = refs[i];
        if (!visible(SUDimensionToDrawingElement(dimension))) continue;
        SUPoint3D start{}, end{}, label{};
        const auto linear = SUDimensionLinearFromDimension(dimension);
        if (SUIsValid(linear)) {
          SUInstancePathRef path_start = SU_INVALID, path_end = SU_INVALID;
          const bool have_points =
              SUDimensionLinearGetStartPoint(linear, &start, &path_start) == SU_ERROR_NONE &&
              SUDimensionLinearGetEndPoint(linear, &end, &path_end) == SU_ERROR_NONE;
          if (SUIsValid(path_start)) SUInstancePathRelease(&path_start);
          if (SUIsValid(path_end)) SUInstancePathRelease(&path_end);
          if (!have_points) continue;
          label = {(start.x + end.x) / 2, (start.y + end.y) / 2, (start.z + end.z) / 2};
          SUDimensionLinearGetTextPosition(linear, &label);
        } else {
          SUPoint3D points[3];
          if (SUDimensionRadialGetLeaderPoints(SUDimensionRadialFromDimension(dimension), points)
              != SU_ERROR_NONE) continue;
          start = points[0];
          end = points[1];
          label = points[2];
        }
        structure.annotations.emplace_back(ExportValue::Object{
            {"text", ExportValue(display_name(dimension, SUDimensionGetText, ""))},
            {"position", export_point(label, transform)},
            {"line", ExportValue(ExportValue::Array{export_point(start, transform),
                                                     export_point(end, transform)})},
            {"owner", ExportValue(owner)}});
      }
    }
  }
  if (SUEntitiesGetNumTexts(entities, &count) == SU_ERROR_NONE && count) {
    std::vector<SUTextRef> refs(count);
    if (SUEntitiesGetTexts(entities, count, refs.data(), &got) == SU_ERROR_NONE) {
      for (size_t i = 0; i < got; ++i) {
        if (!visible(SUTextToDrawingElement(refs[i]))) continue;
        ExportValue::Object annotation{
            {"text", ExportValue(display_name(refs[i], SUTextGetString, ""))},
            {"owner", ExportValue(owner)}};
        SUPoint3D point;
        SUInstancePathRef path = SU_INVALID;
        if (SUTextGetPoint(refs[i], &point, &path) == SU_ERROR_NONE) {
          SUTransformation path_transform;
          if (SUIsValid(path) && SUInstancePathGetTransform(path, &path_transform) == SU_ERROR_NONE)
            SUPoint3DTransform(&path_transform, &point);
          SUVector3D leader;
          auto label = point;
          if (SUTextGetLeaderVector(refs[i], &leader) == SU_ERROR_NONE) {
            label.x += leader.x; label.y += leader.y; label.z += leader.z;
            annotation["line"] = ExportValue(ExportValue::Array{export_point(point, transform),
                                                                export_point(label, transform)});
          }
          annotation["position"] = export_point(label, transform);
        } else {
          double x, y;
          if (SUTextGetScreenPosition(refs[i], &x, &y) == SU_ERROR_NONE)
            annotation["screen"] = ExportValue(ExportValue::Array{ExportValue(x), ExportValue(y)});
        }
        if (SUIsValid(path)) SUInstancePathRelease(&path);
        if (annotation.count("position") || annotation.count("screen"))
          structure.annotations.emplace_back(std::move(annotation));
      }
    }
  }
}

struct PlacedImageData {
  std::vector<unsigned char> rgba;
  int width = 0;
  int height = 0;
};

void collect_line_segments(SUEntitiesRef entities, const SUTransformation* transform,
                           std::vector<LineSeg>& out, const std::vector<std::string>& layer_names,
                           int inherited_layer, int owner);
void collect_placed_images(SUEntitiesRef entities, const SUTransformation* transform,
                           const std::vector<std::string>& layer_names,
                           std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
                           std::vector<MaterialKey>& material_order,
                           std::vector<PlacedImageData>& placed_image_data, int inherited_layer, int owner);

void process_entities(
    SUEntitiesRef entities,
    SUTextureWriterRef texture_writer,
    const SUTransformation* transform,
    std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
    std::vector<MaterialKey>& material_order,
    const std::vector<std::string>& layer_names,
    int layer_index, InheritedPaint paint, ModelStructure& structure, int owner,
    std::vector<PlacedImageData>& images, std::vector<LineSeg>& lines) {
  collect_line_segments(entities, nullptr, lines, layer_names, layer_index, owner);
  collect_placed_images(entities, nullptr, layer_names, chunks, material_order, images, layer_index, owner);
  collect_context_details(entities, transform, structure, owner);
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
        append_face_mesh(faces[i], texture_writer, nullptr, chunks, material_order, face_layer, paint, owner, hidden_states(draw, false));
      }
    }
  }

  size_t num_groups = 0;
  if (SUEntitiesGetNumGroups(entities, &num_groups) == SU_ERROR_NONE && num_groups > 0) {
    std::vector<SUGroupRef> groups(num_groups);
    size_t count = 0;
    if (SUEntitiesGetGroups(entities, num_groups, groups.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUGroupToDrawingElement(groups[i]), true)) continue;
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
                         layer_names, child_layer, inherited_paint(draw, SUGroupToEntity(groups[i]), paint),
                         structure, structure.add_object(owner, display_name(groups[i], SUGroupGetName, "Group"), tag ? layer_names[tag] : "", gt, hidden_states(draw, true), SUGroupToEntity(groups[i])), images, lines);
      }
    }
  }

  size_t num_instances = 0;
  if (SUEntitiesGetNumInstances(entities, &num_instances) == SU_ERROR_NONE && num_instances > 0) {
    std::vector<SUComponentInstanceRef> instances(num_instances);
    size_t count = 0;
    if (SUEntitiesGetInstances(entities, num_instances, instances.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; i++) {
        if (!visible(SUComponentInstanceToDrawingElement(instances[i]), true)) continue;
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
                         layer_names, inst_layer, inherited_paint(draw, SUComponentInstanceToEntity(instances[i]), paint), structure,
                         structure.add_object(owner, display_name(instances[i], SUComponentInstanceGetName,
                             display_name(def, SUComponentDefinitionGetName, "Component").c_str()), tag ? layer_names[tag] : "", it, hidden_states(draw, true), SUComponentInstanceToEntity(instances[i])), images, lines);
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
                           std::vector<LineSeg>& out, const std::vector<std::string>& layer_names,
                           int inherited_layer, int owner) {
  auto assign_layer = [&](LineSeg& seg, SUDrawingElementRef element) {
    const int tag = get_layer_index_for_drawing_element(element, layer_names);
    seg.layer = tag ? tag : inherited_layer;
    seg.owner = owner;
    seg.hidden = hidden_states(element, false);
  };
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
          assign_layer(seg, SUEdgeToDrawingElement(edges[e]));
          assign_layer(seg, SUEdgeToDrawingElement(edges[i]));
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
  size_t polyline_count = 0, got = 0;
  if (SUEntitiesGetNumPolyline3ds(entities, &polyline_count) == SU_ERROR_NONE && polyline_count) {
    std::vector<SUPolyline3dRef> polylines(polyline_count);
    if (SUEntitiesGetPolyline3ds(entities, polyline_count, polylines.data(), &got) == SU_ERROR_NONE) {
      polylines.resize(got);
      for (const auto polyline : polylines) {
        const auto draw = SUPolyline3dToDrawingElement(polyline);
        if (!visible(draw)) continue;
        size_t size = 0;
        if (SUPolyline3dGetNumPoints(polyline, &size) != SU_ERROR_NONE || size < 2) continue;
        std::vector<SUPoint3D> points(size);
        if (SUPolyline3dGetPoints(polyline, size, points.data(), &size) != SU_ERROR_NONE) continue;
        for (auto& point : points) if (transform) SUPoint3DTransform(transform, &point);
        for (size_t i = 1; i < size; ++i) {
          const auto a = points[i - 1], b = points[i];
          LineSeg seg;
          seg.p0[0] = float(a.x * INCH_TO_METER); seg.p0[1] = float(a.y * INCH_TO_METER); seg.p0[2] = float(a.z * INCH_TO_METER);
          seg.p1[0] = float(b.x * INCH_TO_METER); seg.p1[1] = float(b.y * INCH_TO_METER); seg.p1[2] = float(b.z * INCH_TO_METER);
          seg.r = seg.g = seg.b = 32; seg.a = 255;
          assign_layer(seg, draw);
          out.push_back(seg);
        }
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

void collect_placed_images(
    SUEntitiesRef entities,
    const SUTransformation* transform,
    const std::vector<std::string>& layer_names,
    std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
    std::vector<MaterialKey>& material_order,
    std::vector<PlacedImageData>& placed_image_data, int inherited_layer, int owner) {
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
        lmk.owner = owner;
        lmk.hidden = hidden_states(draw, false);
        lmk.shadows = shadow_flags(draw);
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

}

static void export_pbr(SUMaterialRef material, tinygltf::Material& out,
                       std::vector<tinygltf::Image>& images, std::vector<tinygltf::Texture>& textures) {
  if (SUIsInvalid(material)) return;
  struct Map { std::vector<unsigned char> pixels; int width = 0, height = 0; };
  const auto load = [&](auto enabled, auto get) {
    Map map;
    bool on = false;
    SUTextureRef image_texture = SU_INVALID;
    if (enabled(material, &on) != SU_ERROR_NONE || !on ||
        get(material, &image_texture) != SU_ERROR_NONE) return map;
    SUImageRepRef image = SU_INVALID;
    if (SUImageRepCreate(&image) != SU_ERROR_NONE) return map;
    if (SUTextureGetImageRep(image_texture, &image) == SU_ERROR_NONE)
      extract_image_rep_to_rgba(image, map.pixels, map.width, map.height);
    SUImageRepRelease(&image);
    return map;
  };
  const auto add = [&](Map&& map, const char* name) {
    tinygltf::Image image;
    image.name = name;
    image.mimeType = "image/png";
    image.width = map.width;
    image.height = map.height;
    image.component = 4;
    image.bits = 8;
    image.pixel_type = TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    image.image = std::move(map.pixels);
    tinygltf::Texture texture;
    texture.sampler = 0;
    texture.source = static_cast<int>(images.size());
    images.push_back(std::move(image));
    textures.push_back(texture);
    return static_cast<int>(textures.size() - 1);
  };
  auto& pbr = out.pbrMetallicRoughness;
  bool enabled = false;
  if (SUMaterialIsMetalnessEnabled(material, &enabled) == SU_ERROR_NONE && enabled)
    SUMaterialGetMetallicFactor(material, &pbr.metallicFactor);
  if (SUMaterialIsRoughnessEnabled(material, &enabled) == SU_ERROR_NONE && enabled)
    SUMaterialGetRoughnessFactor(material, &pbr.roughnessFactor);
  auto rough = load(SUMaterialIsRoughnessEnabled, SUMaterialGetRoughnessTexture);
  auto metal = load(SUMaterialIsMetalnessEnabled, SUMaterialGetMetallicTexture);
  if (!rough.pixels.empty() || !metal.pixels.empty()) {
    Map packed;
    packed.width = std::max(rough.width, metal.width);
    packed.height = std::max(rough.height, metal.height);
    packed.pixels.resize(static_cast<size_t>(packed.width) * packed.height * 4, 255);
    const auto sample = [&](const Map& src, int x, int y) -> unsigned char {
      if (src.pixels.empty()) return 255;
      return src.pixels[(static_cast<size_t>(y) * src.height / packed.height * src.width +
                         static_cast<size_t>(x) * src.width / packed.width) * 4];
    };
    for (int y = 0; y < packed.height; ++y) {
      for (int x = 0; x < packed.width; ++x) {
        const auto i = (static_cast<size_t>(y) * packed.width + x) * 4;
        packed.pixels[i + 1] = sample(rough, x, y);
        packed.pixels[i + 2] = sample(metal, x, y);
      }
    }
    pbr.metallicRoughnessTexture.index = add(std::move(packed), "metallic-roughness");
  }
  auto normal = load(SUMaterialIsNormalEnabled, SUMaterialGetNormalTexture);
  if (!normal.pixels.empty()) {
    SUMaterialNormalMapStyle style;
    if (SUMaterialGetNormalStyle(material, &style) == SU_ERROR_NONE &&
        style == SUMaterialNormalMapStyle_DirectX)
      for (size_t i = 1; i < normal.pixels.size(); i += 4) normal.pixels[i] = 255 - normal.pixels[i];
    out.normalTexture.index = add(std::move(normal), "normal");
    SUMaterialGetNormalScale(material, &out.normalTexture.scale);
  }
  auto ao = load(SUMaterialIsAOEnabled, SUMaterialGetAOTexture);
  if (!ao.pixels.empty()) {
    out.occlusionTexture.index = add(std::move(ao), "occlusion");
    SUMaterialGetAOStrength(material, &out.occlusionTexture.strength);
  }
}

static ExportValue::Object scene_tags(SUModelRef model, SUSceneRef scene) {
  ExportValue::Object result;
  size_t count = 0, got = 0;
  SUSceneGetNumLayers(scene, &count);
  std::vector<SULayerRef> overrides(count);
  if (count) SUSceneGetLayers(scene, count, overrides.data(), &got);
  overrides.resize(got);
  SUSceneGetNumLayerFolders(scene, &count);
  std::vector<SULayerFolderRef> folders(count);
  got = 0;
  if (count) SUSceneGetLayerFolders(scene, count, folders.data(), &got);
  folders.resize(got);
  if (SUModelGetNumLayers(model, &count) != SU_ERROR_NONE || !count) return result;
  std::vector<SULayerRef> layers(count);
  if (SUModelGetLayers(model, count, layers.data(), &got) != SU_ERROR_NONE) return result;
  for (size_t i = 0; i < got; ++i) {
    SULayerVisibilityDefaultType state;
    SULayerVisibilityNewSceneType unused;
    if (SULayerGetSceneBehavior(layers[i], &state, &unused) != SU_ERROR_NONE) continue;
    const bool flipped = std::any_of(overrides.begin(), overrides.end(),
        [&](SULayerRef layer) { return layer.ptr == layers[i].ptr; });
    bool shown = (state == SULayerVisibilityDefaultType_Visible) != flipped;
    SULayerFolderRef folder = SU_INVALID;
    SULayerGetParentLayerFolder(layers[i], &folder);
    while (shown && SUIsValid(folder)) {
      shown = std::none_of(folders.begin(), folders.end(),
          [&](SULayerFolderRef item) { return item.ptr == folder.ptr; });
      SULayerFolderRef parent = SU_INVALID;
      SULayerFolderGetParentLayerFolder(folder, &parent);
      folder = parent;
    }
    result[get_layer_name(layers[i])] = ExportValue(shown);
  }
  return result;
}

static void collect_scene_visible_tags(SUModelRef model) {
  scene_visible_tags.clear();
  saved_visibility.clear();
  size_t count = 0, got = 0;
  if (SUModelGetNumScenes(model, &count) != SU_ERROR_NONE || !count) return;
  std::vector<SUSceneRef> scenes(count);
  if (SUModelGetScenes(model, count, scenes.data(), &got) != SU_ERROR_NONE) return;
  for (size_t i = 0; i < got; ++i) {
    SavedVisibility visibility{scenes[i], false, false};
    SUSceneGetUseHiddenObjects(scenes[i], &visibility.objects);
    SUSceneGetUseHiddenGeometry(scenes[i], &visibility.geometry);
    saved_visibility.push_back(visibility);
    bool tags = false;
    if (SUSceneGetUseHiddenLayers(scenes[i], &tags) != SU_ERROR_NONE || !tags) continue;
    for (const auto& [name, visible] : scene_tags(model, scenes[i]))
      if (visible.Get<bool>()) scene_visible_tags.insert(name);
  }
}

static bool initially_hidden(const tinygltf::Node& node) {
  return node.extras.Has("hidden") && node.extras.Get("hidden").Get<std::string>().compare(0, 1, "1") == 0;
}

static void filter_geometry_for_views(
    SUModelRef model, const ModelStructure& structure, const std::vector<SULayerRef>& layers,
    const std::vector<std::string>& names,
    std::unordered_map<LayerMaterialKey, GeometryChunk, LayerMaterialKeyHash>& chunks,
    std::vector<MaterialKey>& materials, std::vector<LineSeg>& lines) {
  ExportValue::Object current;
  for (size_t i = 0; i < layers.size(); ++i) current[names[i]] = ExportValue(tag_visible(layers[i]));
  std::vector<ExportValue::Object> views{current};
  for (const auto& view : saved_visibility) {
    bool use_tags = false;
    SUSceneGetUseHiddenLayers(view.scene, &use_tags);
    views.push_back(use_tags ? scene_tags(model, view.scene) : current);
  }
  const auto included = [&](int owner, int layer, const std::string& hidden) {
    for (size_t i = 0; i < views.size(); ++i) {
      const auto allowed = [&](const std::string& name, const std::string& excluded) {
        if (i < excluded.size() && excluded[i] == '1') return false;
        const auto tag = views[i].find(name);
        return tag == views[i].end() || tag->second.Get<bool>() || requested_tags.count(name);
      };
      if (!allowed(names[layer], hidden)) continue;
      bool parents_visible = true;
      for (int id = owner; id > 0; id = structure.objects[id].parent) {
        const auto& object = structure.objects[id];
        if (!allowed(object.tag, object.hidden)) {
          parents_visible = false;
          break;
        }
      }
      if (parents_visible) return true;
    }
    return false;
  };
  std::vector<int> remap(materials.size(), -1);
  for (auto it = chunks.begin(); it != chunks.end();) {
    if (!included(it->first.owner, it->first.layer_index, it->first.hidden)) it = chunks.erase(it);
    else {
      remap[it->second.material_index] = 0;
      ++it;
    }
  }
  std::vector<MaterialKey> used;
  for (size_t i = 0; i < materials.size(); ++i) {
    if (remap[i] < 0) continue;
    remap[i] = static_cast<int>(used.size());
    used.push_back(materials[i]);
  }
  for (auto& item : chunks) item.second.material_index = remap[item.second.material_index];
  materials = std::move(used);
  lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const LineSeg& line) {
    return !included(line.owner, line.layer, line.hidden);
  }), lines.end());
}

static int clone_visible_node(tinygltf::Model& gltf, int index,
                              const std::set<std::string>& hidden_tags) {
  auto node = gltf.nodes[index];
  if (initially_hidden(node)) return -1;
  if (node.extras.Has("tag") && hidden_tags.count(node.extras.Get("tag").Get<std::string>()))
    return -1;
  if (node.name.compare(0, 7, "Layer: ") == 0 && hidden_tags.count(node.name.substr(7)))
    return -1;
  const auto children = std::move(node.children);
  node.children.clear();
  for (const int child : children) {
    const int visible = clone_visible_node(gltf, child, hidden_tags);
    if (visible >= 0) node.children.push_back(visible);
  }
  gltf.nodes.push_back(std::move(node));
  return static_cast<int>(gltf.nodes.size() - 1);
}

static tinygltf::Value saved_views(SUModelRef model, ModelStructure& structure, int scene_index) {
  using Value = tinygltf::Value;
  Value::Array views;
  auto snapshot = [&](const std::string& name, SUCameraRef camera, SUShadowInfoRef shadow, SUSceneRef scene) {
    Value::Object view{{"name", Value(name)}};
    SUPoint3D eye, target;
    SUVector3D up;
    if (SUCameraGetOrientation(camera, &eye, &target, &up) == SU_ERROR_NONE) {
      bool perspective = true, vertical = true;
      double fov = 60, height = 0, aspect = 0, near_plane = 0, far_plane = 0;
      bool two_point = false;
      SUCameraGetPerspective(camera, &perspective);
      SUCameraGetPerspectiveFrustumFOV(camera, &fov);
      SUCameraGetOrthographicFrustumHeight(camera, &height);
      SUCameraGetFOVIsHeight(camera, &vertical);
      SUCameraGetAspectRatio(camera, &aspect);
      SUCameraGetClippingDistances(camera, &near_plane, &far_plane);
      SUCameraGet2D(camera, &two_point);
      auto metres = [](SUPoint3D p) {
        return Value(Value::Array{Value(p.x * INCH_TO_METER), Value(p.y * INCH_TO_METER),
                                  Value(p.z * INCH_TO_METER)});
      };
      view["camera"] = Value(Value::Object{
          {"eye", metres(eye)}, {"target", metres(target)},
          {"up", Value(Value::Array{Value(up.x), Value(up.y), Value(up.z)})},
          {"perspective", Value(perspective)}, {"vertical", Value(vertical)},
          {"fov", Value(fov)}, {"aspect", Value(aspect)}, {"height", Value(height * INCH_TO_METER)},
          {"near", Value(near_plane * INCH_TO_METER)}, {"far", Value(far_plane * INCH_TO_METER)},
          {"twoPoint", Value(two_point)}});
    }
    SUTypedValueRef value = SU_INVALID;
    if (SUIsValid(shadow) && SUTypedValueCreate(&value) == SU_ERROR_NONE) {
      double sun[3];
      bool enabled = true;
      if (SUShadowInfoGetValue(shadow, "DisplayShadows", &value) == SU_ERROR_NONE)
        SUTypedValueGetBool(value, &enabled);
      if (SUShadowInfoGetValue(shadow, "SunDirection", &value) == SU_ERROR_NONE &&
          SUTypedValueGetVector3d(value, sun) == SU_ERROR_NONE)
        view["sun"] = Value(Value::Object{
            {"direction", Value(Value::Array{Value(sun[0]), Value(sun[1]), Value(sun[2])})},
            {"castShadow", Value(enabled)}});
      for (const char* key : {"Latitude", "Longitude", "NorthAngle", "TZOffset", "Light", "Dark"}) {
        double number;
        int32_t integer;
        if (SUShadowInfoGetValue(shadow, key, &value) != SU_ERROR_NONE) continue;
        if (SUTypedValueGetDouble(value, &number) == SU_ERROR_NONE) view[key] = Value(number);
        else if (SUTypedValueGetInt32(value, &integer) == SU_ERROR_NONE) view[key] = Value(integer);
      }
      for (const char* key : {"DaylightSavings", "DisplayOnAllFaces", "DisplayOnGroundPlane",
                              "UseSunForAllShading"}) {
        bool enabled;
        if (SUShadowInfoGetValue(shadow, key, &value) == SU_ERROR_NONE &&
            SUTypedValueGetBool(value, &enabled) == SU_ERROR_NONE) view[key] = Value(enabled);
      }
      int64_t time;
      if (SUShadowInfoGetValue(shadow, "ShadowTime", &value) == SU_ERROR_NONE &&
          SUTypedValueGetTime(value, &time) == SU_ERROR_NONE) view["epoch"] = Value(static_cast<double>(time));
      SUTypedValueRelease(&value);
    }
    SURenderingOptionsRef rendering = SU_INVALID;
    bool use_style = false;
    if (!SUIsValid(scene)) SUModelGetRenderingOptions(model, &rendering);
    else if (SUSceneGetUseRenderingOptions(scene, &use_style) == SU_ERROR_NONE && use_style)
      SUSceneGetRenderingOptions(scene, &rendering);
    value = SU_INVALID;
    if (SUIsValid(rendering) && SUTypedValueCreate(&value) == SU_ERROR_NONE) {
      Value::Object style;
      for (const char* key : {"BackgroundColor", "FogColor", "GroundColor", "HorizonColor", "SkyColor",
                              "FaceFrontColor", "FaceBackColor", "SectionDefaultCutColor", "SectionDefaultFillColor"}) {
        SUColor color;
        if (SURenderingOptionsGetValue(rendering, key, &value) == SU_ERROR_NONE &&
            SUTypedValueGetColor(value, &color) == SU_ERROR_NONE)
          style[key] = Value((static_cast<int>(color.red) << 16) |
                             (static_cast<int>(color.green) << 8) | color.blue);
      }
      for (const char* key : {"DrawGround", "DrawHorizon", "DisplayFog", "DisplaySectionCuts", "SectionCutDrawEdges",
                              "SectionCutFilled", "DisplayText", "DisplayDims", "HideConstructionGeometry"}) {
        bool flag;
        if (SURenderingOptionsGetValue(rendering, key, &value) == SU_ERROR_NONE &&
            SUTypedValueGetBool(value, &flag) == SU_ERROR_NONE) style[key] = Value(flag);
      }
      for (const char* key : {"FogStartDist", "FogEndDist"}) {
        double number;
        if (SURenderingOptionsGetValue(rendering, key, &value) == SU_ERROR_NONE &&
            SUTypedValueGetDouble(value, &number) == SU_ERROR_NONE)
          style[key] = Value(number * INCH_TO_METER);
      }
      for (const char* key : {"RenderMode", "EdgeDisplayMode", "GroundTransparency"}) {
        int32_t number;
        if (SURenderingOptionsGetValue(rendering, key, &value) == SU_ERROR_NONE &&
            SUTypedValueGetInt32(value, &number) == SU_ERROR_NONE) style[key] = Value(number);
      }
      view["style"] = Value(std::move(style));
      SUTypedValueRelease(&value);
    }
    bool use_tags = false;
    if (SUIsValid(scene)) SUSceneGetUseHiddenLayers(scene, &use_tags);
    if (use_tags) view["tags"] = Value(scene_tags(model, scene));
    bool use_sections = false;
    if (SUIsValid(scene) && SUSceneGetUseSectionPlanes(scene, &use_sections) == SU_ERROR_NONE && use_sections) {
      size_t count = 0, got = 0;
      SUSceneGetNumActiveSectionPlanes(scene, &count);
      std::vector<SUSectionPlaneRef> planes(count);
      if (count) SUSceneGetActiveSectionPlanes(scene, count, planes.data(), &got);
      Value::Array selected;
      for (size_t i = 0; i < got; ++i) {
        int64_t id;
        if (SUEntityGetPersistentID(SUSectionPlaneToEntity(planes[i]), &id) == SU_ERROR_NONE)
          selected.emplace_back(std::to_string(id));
      }
      view["sections"] = Value(std::move(selected));
    }
    if (!SUIsValid(scene)) {
      size_t count = 0, got = 0;
      SUModelGetNumLayers(model, &count);
      std::vector<SULayerRef> layers(count);
      if (count && SUModelGetLayers(model, count, layers.data(), &got) == SU_ERROR_NONE) {
        Value::Object visibility;
        for (size_t i = 0; i < got; ++i)
          visibility[get_layer_name(layers[i])] = Value(tag_visible(layers[i]));
        view["tags"] = Value(std::move(visibility));
      }
    }
    views.emplace_back(std::move(view));
  };
  SUCameraRef camera = SU_INVALID;
  SUShadowInfoRef shadow = SU_INVALID;
  SUModelGetCamera(model, &camera);
  SUModelGetShadowInfo(model, &shadow);
  snapshot("Current view", camera, shadow, SU_INVALID);
  size_t count = 0;
  if (SUModelGetNumScenes(model, &count) == SU_ERROR_NONE && count) {
    std::vector<SUSceneRef> scenes(count);
    if (SUModelGetScenes(model, count, scenes.data(), &count) == SU_ERROR_NONE) {
      for (size_t i = 0; i < count; ++i) {
        camera = SU_INVALID;
        shadow = SU_INVALID;
        SUSceneGetCamera(scenes[i], &camera);
        SUSceneGetShadowInfo(scenes[i], &shadow);
        SUStringRef label = SU_INVALID;
        std::string name = "Scene " + std::to_string(i + 1);
        if (SUStringCreate(&label) == SU_ERROR_NONE) {
          size_t length = 0;
          if (SUSceneGetName(scenes[i], &label) == SU_ERROR_NONE &&
              SUStringGetUTF8Length(label, &length) == SU_ERROR_NONE && length) {
            std::vector<char> text(length + 1);
            if (SUStringGetUTF8(label, text.size(), text.data(), &length) == SU_ERROR_NONE)
              name = text.data();
          }
          SUStringRelease(&label);
        }
        snapshot(name, camera, shadow, scenes[i]);
      }
    }
  }
  Value::Object tag_folders;
  size_t tag_count = 0, tags_got = 0;
  if (SUModelGetNumLayers(model, &tag_count) == SU_ERROR_NONE && tag_count) {
    std::vector<SULayerRef> tags(tag_count);
    if (SUModelGetLayers(model, tag_count, tags.data(), &tags_got) == SU_ERROR_NONE) {
      for (size_t i = 0; i < tags_got; ++i) {
        Value::Array path;
        SULayerFolderRef folder = SU_INVALID;
        SULayerGetParentLayerFolder(tags[i], &folder);
        while (SUIsValid(folder)) {
          int64_t id = 0;
          SUEntityGetPersistentID(SULayerFolderToEntity(folder), &id);
          path.emplace_back(Value::Object{{"id", Value(std::to_string(id))},
              {"name", Value(display_name(folder, SULayerFolderGetName, "Tag folder"))}});
          SULayerFolderRef parent = SU_INVALID;
          SULayerFolderGetParentLayerFolder(folder, &parent);
          folder = parent;
        }
        std::reverse(path.begin(), path.end());
        if (!path.empty()) tag_folders[get_layer_name(tags[i])] = Value(std::move(path));
      }
    }
  }
  return Value(Value::Object{{"drawdown", Value(Value::Object{
      {"version", Value(1)}, {"scene", Value(scene_index)}, {"yUp", Value(true)}, {"views", Value(std::move(views))},
      {"sections", Value(std::move(structure.sections))},
      {"annotations", Value(std::move(structure.annotations))}, {"tagFolders", Value(std::move(tag_folders))}})}});
}

static void write_saved_cameras(tinygltf::Model& gltf, tinygltf::Scene& scene) {
  const auto& views = gltf.extras.Get("drawdown").Get("views").Get<ExportValue::Array>();
  const auto vector = [](const ExportValue& array) {
    return SUVector3D{array.Get(0).GetNumberAsDouble(), array.Get(2).GetNumberAsDouble(),
                      -array.Get(1).GetNumberAsDouble()};
  };
  const auto cross = [](SUVector3D a, SUVector3D b) {
    return SUVector3D{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  };
  const auto unit = [](SUVector3D& a) {
    const double length = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    if (!(length > 0)) return false;
    a = {a.x / length, a.y / length, a.z / length};
    return true;
  };
  for (const auto& view : views) {
    if (!view.Has("camera")) continue;
    const auto& pose = view.Get("camera");
    const auto p = vector(pose.Get("eye")), q = vector(pose.Get("target"));
    SUVector3D z{p.x - q.x, p.y - q.y, p.z - q.z};
    if (!unit(z)) continue;
    auto x = cross(vector(pose.Get("up")), z);
    if (!unit(x)) continue;
    const auto y = cross(z, x);
    const double aspect = pose.Get("aspect").GetNumberAsDouble();
    tinygltf::Camera camera;
    camera.name = view.Get("name").Get<std::string>();
    if (pose.Get("perspective").Get<bool>()) {
      camera.type = "perspective";
      double fov = pose.Get("fov").GetNumberAsDouble() * 3.141592653589793 / 180.0;
      if (!pose.Get("vertical").Get<bool>() && aspect > 0)
        fov = 2 * std::atan(std::tan(fov / 2) / aspect);
      if (!(fov > 0 && fov < 3.141592653589793)) continue;
      camera.perspective.yfov = fov;
      if (aspect > 0) camera.perspective.aspectRatio = aspect;
      const double near_plane = pose.Get("near").GetNumberAsDouble();
      const double far_plane = pose.Get("far").GetNumberAsDouble();
      camera.perspective.znear = near_plane > 0 ? near_plane : 0.01;
      if (far_plane > camera.perspective.znear) camera.perspective.zfar = far_plane;
    } else {
      const double height = pose.Get("height").GetNumberAsDouble();
      if (!(height > 0)) continue;
      camera.type = "orthographic";
      camera.orthographic.ymag = height / 2;
      camera.orthographic.xmag = height / 2 * (aspect > 0 ? aspect : 16.0 / 9.0);
      camera.orthographic.znear = 0;
      camera.orthographic.zfar = 10000;
    }
    tinygltf::Node node;
    node.name = camera.name;
    node.camera = static_cast<int>(gltf.cameras.size());
    node.matrix = {x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, p.x, p.y, p.z, 1};
    scene.nodes.push_back(static_cast<int>(gltf.nodes.size()));
    gltf.nodes.push_back(std::move(node));
    gltf.cameras.push_back(std::move(camera));
  }
}

static void embed_png_images(std::vector<tinygltf::Image>& images,
                             std::vector<tinygltf::BufferView>& views,
                             std::vector<unsigned char>& bin) {
  for (auto& image : images) {
    while (bin.size() % 4) bin.push_back(0);
    const auto start = bin.size();
    const auto append = [](void* context, void* data, int size) {
      auto& buffer = *static_cast<std::vector<unsigned char>*>(context);
      const auto* bytes = static_cast<const unsigned char*>(data);
      buffer.insert(buffer.end(), bytes, bytes + size);
    };
    if (!stbi_write_png_to_func(append, &bin, image.width, image.height, image.component,
                                image.image.data(), image.width * image.component)) {
      bin.resize(start);
      continue;
    }
    tinygltf::BufferView view;
    view.buffer = 0;
    view.byteOffset = start;
    view.byteLength = bin.size() - start;
    image.bufferView = static_cast<int>(views.size());
    views.push_back(view);
    std::vector<unsigned char>().swap(image.image);
  }
}

bool convert_model_to_glb(SUModelRef model, const char* output_path) {
  SUTextureWriterRef texture_writer = SU_INVALID;
  if (SUTextureWriterCreate(&texture_writer) != SU_ERROR_NONE) {
    fprintf(stderr, "SUTextureWriterCreate failed\n");
    return false;
  }

  SUEntitiesRef entities = SU_INVALID;
  const SUResult res = SUModelGetEntities(model, &entities);
  if (res != SU_ERROR_NONE) {
    fprintf(stderr, "SUModelGetEntities failed: %d\n", (int)res);
    SUTextureWriterRelease(&texture_writer);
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
  collect_scene_visible_tags(model);
  ModelStructure structure;
  std::vector<PlacedImageData> placed_image_data;
  std::vector<LineSeg> line_segments;
  process_entities(entities, texture_writer, &root, chunks, material_order,
                   layer_names, 0, {}, structure, 0, placed_image_data, line_segments);
  filter_geometry_for_views(model, structure, layer_refs, layer_names, chunks, material_order, line_segments);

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
  std::set<long> used_placed_images;
  for (const auto& key : material_order)
    if (key.texture_id <= -2) used_placed_images.insert(-(key.texture_id + 2));
  for (size_t i = 0; i < placed_image_data.size(); i++) {
    if (!used_placed_images.count(static_cast<long>(i))) continue;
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
    export_pbr(key.pbr, mat, images, textures);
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

  std::set<std::tuple<int, int, std::string, int>> layer_indices;
  for (const auto& kv : chunks)
    if (!kv.second.positions.empty())
      layer_indices.emplace(kv.first.owner, kv.first.layer_index, kv.first.hidden, kv.first.shadows);

  tinygltf::Scene scene;
  size_t buf_offset = 0;
  for (size_t i = 0; i < structure.objects.size(); ++i) {
    const auto& object = structure.objects[i];
    tinygltf::Node node;
    node.name = object.name;
    node.extras = ExportValue(ExportValue::Object{{"modelObject", ExportValue(static_cast<int>(i))}, {"tag", ExportValue(object.tag)}, {"hidden", ExportValue(object.hidden)}, {"instancePath", ExportValue(object.path)}});
    if (object.parent >= 0) {
      const double w = object.transform.values[15];
      for (int j = 0; j < 16; ++j) {
        double v = w ? object.transform.values[j] / w : object.transform.values[j];
        if (j >= 12 && j <= 14) v *= INCH_TO_METER;
        node.matrix.push_back(v);
      }
    }
    gltf.nodes.push_back(std::move(node));
    if (object.parent >= 0) gltf.nodes[object.parent].children.push_back(static_cast<int>(i));
    else scene.nodes.push_back(static_cast<int>(i));
  }
  using MeshEntry = std::pair<int, std::vector<const GeometryChunk*>>;
  std::unordered_map<uint64_t, std::vector<MeshEntry>> mesh_cache;
  for (const auto& [owner, layer_index, hidden, shadows] : layer_indices) {
    std::vector<const GeometryChunk*> parts;
    uint64_t hash = 14695981039346656037ull;
    const auto hash_vector = [&](const auto& vector) {
      const auto* raw = reinterpret_cast<const unsigned char*>(vector.data());
      for (size_t i = 0; i < vector.size() * sizeof(typename std::decay_t<decltype(vector)>::value_type); ++i) {
        hash ^= raw[i];
        hash *= 1099511628211ull;
      }
    };
    for (const MaterialKey& key : material_order) {
      LayerMaterialKey layer;
      layer.owner = owner;
      layer.layer_index = layer_index;
      layer.hidden = hidden;
      layer.shadows = shadows;
      layer.material_key = key;
      const auto found = chunks.find(layer);
      if (found == chunks.end() || found->second.positions.empty()) continue;
      const auto& chunk = found->second;
      parts.push_back(&chunk);
      hash ^= static_cast<uint64_t>(chunk.material_index);
      hash_vector(chunk.positions);
      hash_vector(chunk.normals);
      hash_vector(chunk.uvs);
      hash_vector(chunk.indices);
    }
    const auto equal_chunk = [](const GeometryChunk* a, const GeometryChunk* b) {
      return a->material_index == b->material_index && a->positions == b->positions &&
             a->normals == b->normals && a->uvs == b->uvs && a->indices == b->indices;
    };
    auto& matches = mesh_cache[hash];
    const auto match = std::find_if(matches.begin(), matches.end(), [&](const MeshEntry& entry) {
      return std::equal(parts.begin(), parts.end(), entry.second.begin(), entry.second.end(), equal_chunk);
    });
    int mesh_index;
    if (match != matches.end()) {
      mesh_index = match->first;
    } else {
      tinygltf::Mesh mesh;
      for (const auto* part : parts) {
        const auto& c = *part;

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
    position_bounds(accPos_, c.positions);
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
      mesh_index = static_cast<int>(gltf.meshes.size());
      gltf.meshes.push_back(std::move(mesh));
      matches.emplace_back(mesh_index, std::move(parts));
    }
    tinygltf::Node node;
    node.mesh = mesh_index;
    node.extras = ExportValue(ExportValue::Object{{"hidden", ExportValue(hidden)},
        {"castsShadows", ExportValue((shadows & 1) != 0)},
        {"receivesShadows", ExportValue((shadows & 2) != 0)}});
    node.name = "Layer: " + (layer_index < static_cast<int>(layer_names.size()) ? layer_names[layer_index] : "Layer " + std::to_string(layer_index));
    gltf.nodes[owner].children.push_back(static_cast<int>(gltf.nodes.size()));
    gltf.nodes.push_back(node);
  }

  std::map<std::tuple<int, int, std::string>, std::vector<size_t>> line_batches;
  for (size_t i = 0; i < line_segments.size(); ++i)
    line_batches[{line_segments[i].owner, line_segments[i].layer, line_segments[i].hidden}].push_back(i);
  for (const auto& [key, batch] : line_batches) {
    std::vector<float> line_positions;
    line_positions.reserve(batch.size() * 6);
    for (const auto i : batch) {
      const auto& seg = line_segments[i];
      line_positions.push_back(seg.p0[0]);
      line_positions.push_back(seg.p0[1]);
      line_positions.push_back(seg.p0[2]);
      line_positions.push_back(seg.p1[0]);
      line_positions.push_back(seg.p1[1]);
      line_positions.push_back(seg.p1[2]);
    }
    const size_t line_vertex_count = batch.size() * 2;
    const size_t line_pos_len = line_positions.size() * sizeof(float);
    const size_t line_pos_off = buf_offset;
    buf_offset += line_pos_len;

    std::vector<std::vector<unsigned int>> line_indices_per_color(line_unique_colors.size());
    for (size_t i = 0; i < batch.size(); i++) {
      int c = segment_color_index[batch[i]];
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
    position_bounds(accLinePos_, line_positions);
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
    tinygltf::Node wrapper;
    wrapper.name = "Layer: " + layer_names[std::get<1>(key)];
    wrapper.extras = ExportValue(ExportValue::Object{{"hidden", ExportValue(std::get<2>(key))}});
    wrapper.children.push_back(static_cast<int>(gltf.nodes.size()));
    gltf.nodes.push_back(line_node);
    gltf.nodes[std::get<0>(key)].children.push_back(static_cast<int>(gltf.nodes.size()));
    gltf.nodes.push_back(std::move(wrapper));
  }

  // Keep source-local data together and rotate its root into standard glTF axes.
  for (const int root_node : scene.nodes)
    gltf.nodes[root_node].rotation = {-std::sqrt(0.5), 0, 0, std::sqrt(0.5)};
  std::set<std::string> hidden_tags;
  for (size_t i = 0; i < layer_refs.size(); ++i)
    if (!tag_visible(layer_refs[i])) hidden_tags.insert(layer_names[i]);
  bool has_hidden_geometry = false;
  for (const auto& node : gltf.nodes) {
    if (initially_hidden(node) || (node.name.compare(0, 7, "Layer: ") == 0 && hidden_tags.count(node.name.substr(7))) ||
        (node.extras.Has("tag") && hidden_tags.count(node.extras.Get("tag").Get<std::string>()))) {
      has_hidden_geometry = true;
      break;
    }
  }
  if (has_hidden_geometry) {
    tinygltf::Scene visible;
    visible.name = "Current view";
    for (const auto root_node : scene.nodes) {
      const int index = clone_visible_node(gltf, root_node, hidden_tags);
      if (index >= 0) visible.nodes.push_back(index);
    }
    gltf.scenes.push_back(std::move(visible));
  }
  gltf.extras = saved_views(model, structure, has_hidden_geometry ? 1 : 0);
  SUTextureWriterRelease(&texture_writer);

  if (gltf.meshes.empty()) {
    fprintf(stderr, "No geometry extracted from model.\n");
    return false;
  }

  embed_png_images(images, bufferViews, bin);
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
  write_saved_cameras(gltf, gltf.scenes[0]);

  std::string outPath(output_path);
  bool ok = writer.WriteGltfSceneToFile(&gltf, outPath, true, true, false, true);
  if (!ok) {
    fprintf(stderr, "WriteGltfSceneToFile failed\n");
    return false;
  }
  return true;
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

  const bool ok = convert_model_to_glb(model, output_path);
  SUModelRelease(&model);
  SUTerminate();
  return ok;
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

  if (argc != 3 && argc != 4) {
    fprintf(stderr, "Usage: skp2glb <input.skp> <output.glb> [included-tags.json]\n");
    return 1;
  }
  const char* input = argv[1];
  const char* output = argv[2];

  if (argc == 4) {
    std::ifstream options(argv[3]);
    const auto tags = nlohmann::json::parse(options, nullptr, false);
    if (!tags.is_array() || !std::all_of(tags.begin(), tags.end(), [](const auto& tag) {
          return tag.is_string();
        })) {
      std::fprintf(stderr, "Expected a JSON array of tag names\n");
      return 1;
    }
    for (const auto& tag : tags) requested_tags.insert(tag.get<std::string>());
  }
  if (!convert_skp_to_glb(input, output)) {
    return 1;
  }
  return 0;
}
