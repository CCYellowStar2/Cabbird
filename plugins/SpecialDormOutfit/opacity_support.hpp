#pragma once
#include "runtime_helpers.hpp"
#include "store_part.hpp"
#include <algorithm>
#include <array>

namespace special_dorm {
// Use the game's renderer setter/token API. No shared material or texture is edited.
class OpacitySupport {
    using Managed=ManagedRef;
    struct Entry {
        Managed renderer,rendererData;bool nativeHidden{};
        std::vector<Managed> tokens;
        float percent{};
        int mesh{};int oldOrder{};bool orderChanged{};
    };
    std::map<int, Entry> entries_;
    static void Cancel(Runtime& r, Entry& entry) {
        CleanupBatch cleanup;
        cleanup.Step([&]{if(entry.nativeHidden&&Alive(r,entry.renderer.Get(r))){auto layer=r.Enum("Lens.Gameplay.Managers.ERenderLayer","Editor");Invoke(r,entry.rendererData.Get(r),"CancelEnable","System.Void",{"Lens.Gameplay.Managers.ERenderLayer"},{&layer});}entry.nativeHidden=false;});
        for(auto it=entry.tokens.begin();it!=entry.tokens.end();){bool done=false;cleanup.Step([&]{if(Alive(r,entry.renderer.Get(r)))Invoke(r,it->Get(r),"Cancel","System.Boolean");done=true;});if(done)it=entry.tokens.erase(it);else ++it;}
        cleanup.Step([&]{if(entry.orderChanged&&Alive(r,entry.renderer.Get(r)))Invoke(r,entry.renderer.Get(r),"set_sortingOrder","System.Void",{"System.Int32"},{&entry.oldOrder});entry.orderChanged=false;});cleanup.Finish();
    }
public:
    std::map<int,std::map<std::string,int>> rendererGroups;
    std::string error;
    std::size_t Count() const { return entries_.size(); }
    void Clear(Runtime& r) {
        CleanupBatch cleanup;for(auto it=entries_.begin();it!=entries_.end();){bool done=false;cleanup.Step([&]{Cancel(r,it->second);done=true;});if(done)it=entries_.erase(it);else ++it;}cleanup.Finish();error.clear();
    }
    // Only inspect already identified local paid avatars. No roster/scene scan,
    // mesh split or texture repaint is performed by this per-update maintenance.
    bool KeepStoreHidden(Runtime& r,const std::map<int,ManagedRef>& avatars) {
        bool ready=false,complete=true;
        for(const auto& [slot,ref]:avatars){
            auto* avatar=ref.Get(r);if(!Alive(r,avatar)){complete=false;continue;}
            auto* part=StoreClothingPart(r,avatar);if(!part){complete=false;continue;}
            bool found=false;
            for(auto* data:r.Items(r.Ref(part,"renderers"),128)){
                if(r.View().ReadString(r.Ref(data,"name","System.String")).value_or("")!="mesh_clothtrans")continue;
                auto* renderer=r.Ref(data,"renderer","UnityEngine.SkinnedMeshRenderer");if(!Alive(r,renderer))continue;
                auto* mesh=Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh");if(!Alive(r,mesh))continue;
                const int id=r.Value<int>(Invoke(r,renderer,"GetInstanceID","System.Int32"));
                const int meshId=r.Value<int>(Invoke(r,mesh,"GetInstanceID","System.Int32"));
                auto old=entries_.find(id);
                if(old!=entries_.end()&&(old->second.renderer.Get(r)!=renderer||old->second.rendererData.Get(r)!=data||old->second.mesh!=meshId)){
                    Cancel(r,old->second);entries_.erase(old);
                }
                auto [it,added]=entries_.try_emplace(id);auto& entry=it->second;
                if(added){entry.renderer=Managed(r,renderer);entry.rendererData=Managed(r,data);entry.mesh=meshId;}
                const bool visible=r.Value<bool>(Invoke(r,renderer,"get_enabled","System.Boolean"));
                if(!entry.nativeHidden||visible){
                    entry.nativeHidden=true;bool enabled=false;auto layer=r.Enum("Lens.Gameplay.Managers.ERenderLayer","Editor");
                    Invoke(r,data,"ApplyEnable","System.Void",{"System.Boolean","Lens.Gameplay.Managers.ERenderLayer"},{&enabled,&layer});
                }
                entry.percent=0;ready=true;found=true;
            }
            if(!found)complete=false;
        }
        return ready&&complete;
    }
    void Update(Runtime& r, const std::map<int, std::pair<Object*, int>>& targets, const std::map<int,std::array<float,5>>& levels, bool skipPaid = false) {
        if (targets.empty()) { Clear(r); return; }
        struct Wanted{Object* renderer;int mesh;float percent;int orderOffset;bool toggleOnly;Object* rendererData;};std::map<int,Wanted> renderers;
        bool inactive = true;
        for (const auto& [slot, target] : targets) {
            if (!rendererGroups.contains(target.second)||!levels.contains(target.second)||!Alive(r,target.first))continue;
            const auto& groups=rendererGroups.at(target.second);const auto& opacity=levels.at(target.second);
            if(target.second==104045 && !skipPaid){
                auto* part=StoreClothingPart(r,target.first);if(!part)continue;
                for(auto* data:r.Items(r.Ref(part,"renderers"),128)){
                    if(r.View().ReadString(r.Ref(data,"name","System.String")).value_or("")!="mesh_clothtrans")continue;
                    auto* renderer=r.Ref(data,"renderer","UnityEngine.SkinnedMeshRenderer");if(!Alive(r,renderer))continue;
                    auto* mesh=Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh");if(!Alive(r,mesh))continue;
                    int id=r.Value<int>(Invoke(r,renderer,"GetInstanceID","System.Int32")),meshId=r.Value<int>(Invoke(r,mesh,"GetInstanceID","System.Int32"));
                    renderers[id]={renderer,meshId,opacity[1],0,true,data};
                }continue;
            }
            const auto name = r.View().ReadString(Invoke(r, target.first, "get_name", "System.String")).value_or("");
            auto* go = Invoke(r, target.first, "get_gameObject", "UnityEngine.GameObject");
            auto* list = Invoke(r, go, "GetComponentsInChildren", "UnityEngine.Component[]", {"System.Type", "System.Boolean"},
                {r.SystemType("UnityEngine.SkinnedMeshRenderer"), &inactive});
            for (auto* renderer : r.Items(list, 128)) {
                const auto rendererName = r.View().ReadString(Invoke(r, renderer, "get_name", "System.String")).value_or("");
                auto group=groups.find(rendererName);if(group==groups.end())continue;
                auto* mesh = Invoke(r, renderer, "get_sharedMesh", "UnityEngine.Mesh");
                if (!Alive(r, mesh)) continue; // Avatar parts are assembled asynchronously.
                const auto id = r.Value<int>(Invoke(r, renderer, "GetInstanceID", "System.Int32"));
                const auto meshId = r.Value<int>(Invoke(r, mesh, "GetInstanceID", "System.Int32"));
                int order=target.second==104045?0:group->second==1?20:group->second==2?10:0;
                if(target.second==105008&&rendererName=="mesh_clothtrans")order=24;
                if(target.second==105008&&rendererName=="mesh_special_misha_decor")order=26;
                renderers[id] = {renderer, meshId,std::clamp(opacity[group->second],0.f,100.f),order,false,nullptr};
            }
        }
        for (auto it = entries_.begin(); it != entries_.end();) {
            auto found = renderers.find(it->first);
            if (found != renderers.end() && it->second.renderer.Get(r) == found->second.renderer &&
                it->second.mesh == found->second.mesh && it->second.percent == found->second.percent && it->second.rendererData.Get(r)==found->second.rendererData) { ++it; continue; }
            Cancel(r, it->second); it = entries_.erase(it);
        }
        error.clear();
        auto layer = r.Enum("Lens.Gameplay.Managers.ERenderLayer", "Editor");
        for (const auto& [id, renderer] : renderers) {
            if (entries_.contains(id)) continue;
            float percent=renderer.percent;auto& entry=entries_.try_emplace(id).first->second;entry.renderer=Managed(r,renderer.renderer);entry.percent=percent;entry.mesh=renderer.mesh;
            try {
                entry.oldOrder=r.Value<int>(Invoke(r,renderer.renderer,"get_sortingOrder","System.Int32"));
                int order=entry.oldOrder+renderer.orderOffset;
                if(order!=entry.oldOrder){Invoke(r,renderer.renderer,"set_sortingOrder","System.Void",{"System.Int32"},{&order});entry.orderChanged=true;}
                if(renderer.rendererData){
                    entry.rendererData=Managed(r,renderer.rendererData);
                    if(percent==0){bool enabled=false;entry.nativeHidden=true;Invoke(r,renderer.rendererData,"ApplyEnable","System.Void",{"System.Boolean","Lens.Gameplay.Managers.ERenderLayer"},{&enabled,&layer});}
                    continue;
                }
                if(percent>=100)continue;
                Object* token{};
                if(!renderer.toggleOnly){auto fade = percent / 100.0f;
                token = r.Invoke(r.Method("Lens.Gameplay.Managers.RendererSetterExtension", "AZSetFade", "@value",
                    {"UnityEngine.Renderer", "System.Single", "Lens.Gameplay.Managers.ERenderLayer"}, true),
                    nullptr, {renderer.renderer, &fade, &layer});
                entry.tokens.emplace_back(r, token);
                Require(r.Value<bool>(Invoke(r, token, "get_isValid", "System.Boolean")), "Native renderer fade was rejected");}
                if (percent == 0.0f) {
                    bool enabled = false;
                    token = r.Invoke(r.Method("Lens.Gameplay.Managers.RendererSetterExtension", "AZSetEnable", "@value",
                        {"UnityEngine.Renderer", "System.Boolean", "Lens.Gameplay.Managers.ERenderLayer"}, true),
                        nullptr, {renderer.renderer, &enabled, &layer});
                    entry.tokens.emplace_back(r, token);
                    Require(r.Value<bool>(Invoke(r, token, "get_isValid", "System.Boolean")), "Native garment hiding was rejected");
                }

            } catch (const std::exception& e) { error=e.what();try{Cancel(r,entry);entries_.erase(id);}catch(...){error+="; opacity cleanup pending";}throw; }
        }
    }
};
} // namespace special_dorm
