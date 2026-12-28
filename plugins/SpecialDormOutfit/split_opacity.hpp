#pragma once
#include "readable_mesh.hpp"
#include "runtime_helpers.hpp"
#include "store_part.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace special_dorm {
// Transient, per-display appearance preview. The source mesh stays untouched:
// two transient Unity meshes share its vertex streams, each with its own index
// subset. Bone-weighted bow/flower islands are the bow layer; every other
// island stays on the native renderer as the garment/sleeve/skirt layer.
class SplitOpacitySupport {
  using Managed = ManagedRef;
  struct Entry {
    Managed renderer, sourceMesh, garmentMesh, bowRenderer, bowMesh;
    std::vector<Managed> tokens;
    bool attached{};
    float garment{-1.f}, bow{-1.f};
  };
  std::map<int, Entry> entries_;
  // Unity may replace the native renderer with a shorter bone palette while
  // the GPU mesh stays identical. Reuse the partition learned from the same
  // vertex/index data only as a whole-mesh match.
  std::vector<int> cachedBowFaces, cachedGarmentFaces, cachedTriangles;
  std::vector<MeshBoneWeight> cachedWeights;

  static void Destroy(Runtime &r, Object *object) {
    if (!Alive(r, object))
      return;
    r.Invoke(r.Method("UnityEngine.Object", "Destroy", "System.Void",
                      {"UnityEngine.Object"}, true),
             nullptr, {object});
  }
  // These Unity objects arrive before their GC handles are registered. Keep a
  // temporary owner so a failed registration cannot orphan them.
  class TransientObject {
    Runtime &r_;
    Object *object_;
  public:
    TransientObject(Runtime &r, Object *object) : r_(r), object_(object) {}
    TransientObject(const TransientObject &) = delete;
    TransientObject &operator=(const TransientObject &) = delete;
    ~TransientObject() {
      if (!object_)
        return;
      try {
        Destroy(r_, object_);
      } catch (...) {
      }
    }
    Object *Get() const { return object_; }
    Object *Release() noexcept {
      auto *object = object_;
      object_ = nullptr;
      return object;
    }
  };
  class TransientToken {
    Runtime &r_;
    Object *token_;
    Object *owner_;
  public:
    TransientToken(Runtime &r, Object *token, Object *owner) : r_(r), token_(token), owner_(owner) {}
    TransientToken(const TransientToken &) = delete;
    TransientToken &operator=(const TransientToken &) = delete;
    ~TransientToken() {
      if (!token_)
        return;
      try {
        // Tokens are boxed value types; only the renderer is a Unity object.
        if (Alive(r_, owner_))
          Invoke(r_, token_, "Cancel", "System.Boolean");
      } catch (...) {
      }
    }
    Object *Release() noexcept {
      auto *token = token_;
      token_ = nullptr;
      return token;
    }
  };
  static void Triangles(Runtime &r, Object *mesh,
                        const std::vector<int> &indices) {
    int zero = 0;
    Require(!indices.empty() &&
                indices.size() <=
                    static_cast<std::size_t>(std::numeric_limits<int>::max()),
            "Bow split produced an empty or oversized triangle list");
    auto *array = ReadableMesh::Buffer(r, "System.Int32", indices.size(),
                                       indices.data(), sizeof(int));
    Invoke(r, mesh, "SetTriangles", "System.Void",
           {"System.Int32[]", "System.Int32"}, {array, &zero});
    Require(r.Value<std::uint32_t>(Invoke(r, mesh, "GetIndexCount",
                                          "System.UInt32", {"System.Int32"},
                                          {&zero})) == indices.size(),
            "Bow split index write was rejected");
  }
  static void Cancel(Runtime &r, Entry &entry) {
    CleanupBatch cleanup;
    for (auto it = entry.tokens.begin(); it != entry.tokens.end();) {
      bool cancelled = false;
      cleanup.Step([&] {
        if (auto *value = it->Get(r); value && Alive(r, entry.renderer.Get(r)))
          Invoke(r, value, "Cancel", "System.Boolean");
        cancelled = true;
      });
      if (cancelled)
        it = entry.tokens.erase(it);
      else
        ++it;
    }
    cleanup.Finish();
  }
  static void Fade(Runtime &r, Object *renderer, float percent, Entry &entry,
                   const char *failure) {
    if (!Alive(r, renderer) || percent >= 100.f)
      return;
    auto layer = r.Enum("Lens.Gameplay.Managers.ERenderLayer", "Editor");
    float fade = percent / 100.f;
    auto *token =
        r.Invoke(r.Method("Lens.Gameplay.Managers.RendererSetterExtension",
                          "AZSetFade", "@value",
                          {"UnityEngine.Renderer", "System.Single",
                           "Lens.Gameplay.Managers.ERenderLayer"},
                          true),
                 nullptr, {renderer, &fade, &layer});
    Require(token, failure);
    TransientToken pending(r, token, renderer);
    entry.tokens.emplace_back(r, token);
    token = pending.Release();
    Require(r.Value<bool>(Invoke(r, token, "get_isValid", "System.Boolean")),
            failure);
    if (percent <= 0.f) {
      bool enabled = false;
      token =
          r.Invoke(r.Method("Lens.Gameplay.Managers.RendererSetterExtension",
                            "AZSetEnable", "@value",
                            {"UnityEngine.Renderer", "System.Boolean",
                             "Lens.Gameplay.Managers.ERenderLayer"},
                            true),
                   nullptr, {renderer, &enabled, &layer});
      Require(token, failure);
      TransientToken enablePending(r, token, renderer);
      entry.tokens.emplace_back(r, token);
      token = enablePending.Release();
      Require(r.Value<bool>(Invoke(r, token, "get_isValid", "System.Boolean")),
              failure);
    }
  }
  static void Apply(Runtime &r, Entry &entry, float garment, float bow,
                    const char *failure) {
    Cancel(r, entry);
    try {
      auto *source = entry.renderer.Get(r);
      auto *clone = entry.bowRenderer.Get(r);
      Require(Alive(r, source), "Bow split source renderer disappeared");
      const bool showGarment = garment > 0.f;
      const bool showBow = bow > 0.f;
      // Keep the native renderer enabled whenever at least one layer is
      // visible. In bow-only mode the native renderer itself displays the bow,
      // so game-driven pose, culling and character switching apply directly.
      auto *nativeMesh = !showGarment && showBow
                             ? entry.bowMesh.Get(r)
                             : entry.garmentMesh.Get(r);
      auto *current = Invoke(r, source, "get_sharedMesh", "UnityEngine.Mesh");
      if (current != nativeMesh)
        Invoke(r, source, "set_sharedMesh", "System.Void", {"UnityEngine.Mesh"},
               {nativeMesh});
      bool nativeEnabled = r.Value<bool>(
          Invoke(r, source, "get_enabled", "System.Boolean"));
      auto *sourceObject =
          Invoke(r, source, "get_gameObject", "UnityEngine.GameObject");
      bool active = Alive(r, sourceObject) &&
                    r.Value<bool>(Invoke(r, sourceObject,
                                         "get_activeInHierarchy",
                                         "System.Boolean"));
      if (Alive(r, clone)) {
        // The clone only renders the second layer when both are visible.
        // Its enable flag mirrors the native renderer, which we no longer
        // disable for garment-only hiding.
        bool cloneEnabled = showGarment && showBow && nativeEnabled;
        Invoke(r, clone, "set_enabled", "System.Void", {"System.Boolean"},
               {&cloneEnabled});
        auto *cloneObject =
            Invoke(r, clone, "get_gameObject", "UnityEngine.GameObject");
        if (Alive(r, cloneObject))
          Invoke(r, cloneObject, "SetActive", "System.Void", {"System.Boolean"},
                 {&active});
      }
      if (!showGarment && !showBow)
        Fade(r, source, garment, entry, failure);
      entry.garment = garment;
      entry.bow = bow;
    } catch (...) {
      Cancel(r, entry);
      throw;
    }
  }
  static void Release(Runtime &r, Entry &entry) {
    CleanupBatch cleanup;
    cleanup.Step([&] { Cancel(r, entry); });
    cleanup.Step([&] {
      if (entry.attached && Alive(r, entry.renderer.Get(r)) &&
          Alive(r, entry.sourceMesh.Get(r))) {
        // The combat presentation may already have installed its own mesh.
        // Only undo a mesh that is still ours.
        auto *current = Invoke(r, entry.renderer.Get(r), "get_sharedMesh",
                               "UnityEngine.Mesh");
        if (current == entry.garmentMesh.Get(r) ||
            current == entry.bowMesh.Get(r))
          Invoke(r, entry.renderer.Get(r), "set_sharedMesh", "System.Void",
                 {"UnityEngine.Mesh"}, {entry.sourceMesh.Get(r)});
      }
      entry.attached = false;
    });
    cleanup.Step([&] {
      if (auto *renderer = entry.bowRenderer.Get(r); Alive(r, renderer)) {
        auto *go =
            Invoke(r, renderer, "get_gameObject", "UnityEngine.GameObject");
        if (Alive(r, go)) {
          bool no = false;
          Invoke(r, go, "SetActive", "System.Void", {"System.Boolean"}, {&no});
        }
      }
    });
    cleanup.Step([&] {
      if (auto *renderer = entry.bowRenderer.Get(r); Alive(r, renderer))
        Destroy(
            r, Invoke(r, renderer, "get_gameObject", "UnityEngine.GameObject"));
    });
    cleanup.Step([&] { Destroy(r, entry.bowMesh.Get(r)); });
    cleanup.Step([&] { Destroy(r, entry.garmentMesh.Get(r)); });
    cleanup.Finish();
  }

public:
  std::size_t Count() const { return entries_.size(); }
  std::string error;
  std::size_t lastBowTriangles{}, lastGarmentTriangles{};
  std::function<void(const std::string &)> log;

  void Clear(Runtime &r) {
    CleanupBatch cleanup;
    for (auto it = entries_.begin(); it != entries_.end();) {
      bool done = false;
      cleanup.Step([&] {
        Release(r, it->second);
        done = true;
      });
      if (done)
        it = entries_.erase(it);
      else
        ++it;
    }
    cleanup.Finish();
    error.clear();
    lastBowTriangles = lastGarmentTriangles = 0;
  }

  // targets are the already-authorized displays prepared by DisplayRetarget.
  // This class never searches rosters and is not a general garment patcher.
  void Update(Runtime &r,
              const std::map<int, std::pair<Object *, int>> &targets,
              bool enabled, float garmentPercent, float bowPercent) {
    std::string unavailable;
    std::map<int, Object *> wanted;
    error.clear();
    if (enabled) {
      for (const auto &[slot, target] : targets) {
        if (target.second != 104045 || !Alive(r, target.first))
          continue;
        auto *part = StoreClothingPart(r, target.first);
        if (!part)
          continue;
        for (auto *data : r.Items(r.Ref(part, "renderers"), 128)) {
          if (r.View()
                  .ReadString(r.Ref(data, "name", "System.String"))
                  .value_or("") != "mesh_clothtrans")
            continue;
          auto *renderer =
              r.Ref(data, "renderer", "UnityEngine.SkinnedMeshRenderer");
          if (!Alive(r, renderer)) {
            unavailable = "Bow split renderer unavailable";
            continue;
          }
          auto id = r.Value<int>(
              Invoke(r, renderer, "GetInstanceID", "System.Int32"));
          wanted[id] = renderer;
        }
      }
    }
    if (wanted.empty()) {
      if (!entries_.empty() && log)
        log("Split cleared: no active layered displays");
      Clear(r);
      error = unavailable;
      return;
    }
    CleanupBatch cleanup;
    for (auto it = entries_.begin(); it != entries_.end();) {
      auto row = wanted.find(it->first);
      auto *renderer = it->second.renderer.Get(r);
      bool same = row != wanted.end() && row->second == renderer &&
                  Alive(r, renderer) && Alive(r, it->second.bowRenderer.Get(r));
      if (same) {
        auto *mesh = Invoke(r, renderer, "get_sharedMesh", "UnityEngine.Mesh");
        // A replaced source mesh or a reset by the native renderer means the
        // transient split no longer owns this display.
        same = mesh == it->second.garmentMesh.Get(r) ||
               mesh == it->second.bowMesh.Get(r);
      }
      if (same) {
        ++it;
        continue;
      }
      bool done = false;
      if (log)
        log("Split invalidated: renderer=" + std::to_string(it->first) +
            " stillWanted=" + std::to_string(row != wanted.end()) +
            " rendererAlive=" + std::to_string(Alive(r, renderer)) +
            " cloneAlive=" +
            std::to_string(Alive(r, it->second.bowRenderer.Get(r))));
      cleanup.Step([&] {
        Release(r, it->second);
        done = true;
      });
      if (done)
        it = entries_.erase(it);
      else
        ++it;
    }
    cleanup.Finish();
    for (const auto &[id, renderer] : wanted) {
      if (entries_.contains(id))
        continue;
      auto &entry = entries_.try_emplace(id).first->second;
      entry.renderer = Managed(r, renderer);
      auto *current = Invoke(r, renderer, "get_sharedMesh", "UnityEngine.Mesh");
      Require(Alive(r, current), "Bow split source mesh unavailable");
      entry.sourceMesh = Managed(r, current);
      try {
        Require(r.Value<int>(Invoke(r, current, "get_subMeshCount",
                                    "System.Int32")) == 1,
                "Bow split expects one submesh on mesh_clothtrans");
        auto data = ReadableMesh::Capture(r, current);
        Require(data.triangles.size() % 3 == 0,
                "Bow split index buffer is not triangle-aligned");
        const int count = static_cast<int>(data.positions.size());
        Require(count > 0 && data.weights.size() == data.positions.size(),
                "Bow split vertex data incomplete");
        auto *bones =
            Invoke(r, renderer, "get_bones", "UnityEngine.Transform[]");
        std::vector<bool> bowBone(r.Items(bones, 2048).size(), false);
        std::size_t boneIndex = 0;
        for (auto *bone : r.Items(bones, 2048)) {
          auto name = Alive(r, bone)
                          ? r.View()
                                .ReadString(Invoke(r, bone, "get_name",
                                                   "System.String"))
                                .value_or("")
                          : std::string{};
          bowBone[boneIndex++] = name.find("ClothBow") != std::string::npos ||
                                 name.find("ClothFlower") != std::string::npos;
        }
        std::vector<int> parent(count);
        for (int i = 0; i < count; ++i)
          parent[i] = i;
        auto find = [&](int value) {
          while (parent[value] != value) {
            parent[value] = parent[parent[value]];
            value = parent[value];
          }
          return value;
        };
        for (std::size_t i = 0; i < data.triangles.size(); i += 3) {
          auto a = data.triangles[i], b = data.triangles[i + 1],
               c = data.triangles[i + 2];
          Require(a >= 0 && b >= 0 && c >= 0 && a < count && b < count &&
                      c < count,
                  "Bow split triangle references a missing vertex");
          int ra = find(a), rb = find(b), rc = find(c);
          if (ra != rb)
            parent[rb] = ra;
          if (rc != find(a))
            parent[find(rc)] = find(a);
        }
        std::vector<double> weight(count, 0), bowWeight(count, 0);
        bool completePalette = true;
        for (int i = 0; i < count; ++i) {
          const auto &w = data.weights[i];
          for (int k = 0; k < 4; ++k) {
            Require(std::isfinite(w.weights[k]) && w.weights[k] >= 0.f,
                    "Bow split skin weight differs");
            if (w.weights[k] == 0.f)
              continue;
            const int bone = w.indices[k];
            Require(bone >= 0, "Bow split bone index is negative");
            if (static_cast<std::size_t>(bone) >= bowBone.size()) {
              completePalette = false;
              continue;
            }
            weight[i] += w.weights[k];
            if (bowBone[bone])
              bowWeight[i] += w.weights[k];
          }
          const auto root = find(i);
          if (root != i) {
            weight[root] += weight[i];
            bowWeight[root] += bowWeight[i];
          }
        }
        std::vector<bool> bowIsland(count, false);
        for (std::size_t i = 0; i < data.triangles.size(); i += 3) {
          const int root = find(data.triangles[i]);
          bowIsland[root] =
              weight[root] > 0 && bowWeight[root] / weight[root] >= .99;
        }
        std::vector<int> bowFaces, garmentFaces;
        bowFaces.reserve(data.triangles.size());
        garmentFaces.reserve(data.triangles.size());
        for (std::size_t i = 0; i < data.triangles.size(); i += 3) {
          auto &out =
              bowIsland[find(data.triangles[i])] ? bowFaces : garmentFaces;
          out.insert(out.end(), data.triangles.begin() + i,
                     data.triangles.begin() + i + 3);
        }
        if (!completePalette) {
          bool sameGeometry =
              cachedTriangles == data.triangles &&
              cachedWeights.size() == data.weights.size() &&
              std::memcmp(cachedWeights.data(), data.weights.data(),
                          data.weights.size() * sizeof(MeshBoneWeight)) == 0;
          Require(sameGeometry && !cachedBowFaces.empty() &&
                      !cachedGarmentFaces.empty(),
                  "Bow split bone palette differs on an unknown mesh");
          bowFaces = cachedBowFaces;
          garmentFaces = cachedGarmentFaces;
        } else if (!cachedTriangles.empty() &&
                   cachedTriangles == data.triangles &&
                   cachedWeights.size() == data.weights.size() &&
                   std::memcmp(cachedWeights.data(), data.weights.data(),
                               data.weights.size() * sizeof(MeshBoneWeight)) ==
                       0) {
          bowFaces = cachedBowFaces;
          garmentFaces = cachedGarmentFaces;
        }
        Require(!bowFaces.empty() && !garmentFaces.empty(),
                "Bow split could not identify both layers");
        if (cachedTriangles != data.triangles ||
            cachedWeights.size() != data.weights.size() ||
            std::memcmp(cachedWeights.data(), data.weights.data(),
                        data.weights.size() * sizeof(MeshBoneWeight)) != 0) {
          cachedBowFaces = bowFaces;
          cachedGarmentFaces = garmentFaces;
          cachedTriangles = data.triangles;
          cachedWeights = data.weights;
        }
        TransientObject garment(r, ReadableMesh::Create(r, current, data));
        entry.garmentMesh = Managed(r, garment.Get());
        garment.Release();
        Triangles(r, entry.garmentMesh.Get(r), garmentFaces);
        TransientObject bow(r, ReadableMesh::Create(r, current, data));
        entry.bowMesh = Managed(r, bow.Get());
        bow.Release();
        Triangles(r, entry.bowMesh.Get(r), bowFaces);
        auto *parentBone = Invoke(
            r, Invoke(r, renderer, "get_transform", "UnityEngine.Transform"),
            "get_parent", "UnityEngine.Transform");
        bool keepWorld = false;
        auto *clone = r.Invoke(
            r.Method("UnityEngine.Object", "Instantiate", "UnityEngine.Object",
                     {"UnityEngine.Object", "UnityEngine.Transform",
                      "System.Boolean"},
                     true),
            nullptr, {renderer, parentBone, &keepWorld});
        Require(clone && Alive(r, clone), "Bow split clone could not be created");
        TransientObject ownedClone(r, clone);
        entry.bowRenderer = Managed(r, clone);
        ownedClone.Release();
        auto *go = Invoke(r, clone, "get_gameObject", "UnityEngine.GameObject");
        Require(Alive(r, go), "Bow split clone has no active GameObject");
        Invoke(r, go, "set_name", "System.Void", {"System.String"},
               {r.String("mesh_clothtrans_bow_split")});
        Invoke(r, clone, "set_sharedMesh", "System.Void", {"UnityEngine.Mesh"},
               {entry.bowMesh.Get(r)});
        bool enable = true;
        Invoke(r, clone, "set_enabled", "System.Void", {"System.Boolean"},
               {&enable});
        Invoke(r, renderer, "set_sharedMesh", "System.Void",
               {"UnityEngine.Mesh"}, {entry.garmentMesh.Get(r)});
        entry.attached = true;
        lastBowTriangles = bowFaces.size() / 3;
        lastGarmentTriangles = garmentFaces.size() / 3;
        if (log)
          log("Split attached: renderer=" + std::to_string(id) +
              " instance=" +
              std::to_string(r.Value<int>(Invoke(r, renderer, "GetInstanceID",
                                                  "System.Int32"))) +
              " mesh=" +
              std::to_string(reinterpret_cast<std::uintptr_t>(current)));
      } catch (const std::exception &e) {
        error = e.what();
        try {
          Release(r, entry);
          entries_.erase(id);
        } catch (...) {
          error += "; bow split cleanup pending";
        }
        throw;
      }
    }
    error = unavailable;
    for (auto &[id, entry] : entries_) {
      const float garment = std::clamp(garmentPercent, 0.f, 100.f);
      const float bow = std::clamp(bowPercent, 0.f, 100.f);
      try {
        // Native presentation controllers may restore renderer flags without
        // replacing the mesh. Reassert the transient layer tokens every tick
        // rather than trusting a cached percentage.
        Apply(r, entry, garment, bow,
              "Native bow/garment opacity was rejected");
      } catch (const std::exception &e) {
        error = e.what();
        throw;
      }
    }
  }
};
} // namespace special_dorm
