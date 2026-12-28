// SpecialAppearanceandOpacity: explicitly selected special dorm looks, never ordinary pajamas.
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "display_retarget.hpp"
#include "store_part.hpp"
#include "ownership_support.hpp"
#include "mesh_partitions.hpp"
#include "opacity_support.hpp"
#include "split_opacity.hpp"
#include "skin_tone_support.hpp"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include "ui_mailbox.hpp"
#include "region_reload.hpp"
#include "setting_migration.hpp"
#include <cstdio>
#include <limits>
namespace {
using namespace cabbird::plugins;using namespace cabbird::plugins::automation;
using cabbird::plugins::native::Object;using cabbird::sdk::Ok;using cabbird::sdk::Localizer;using Clock=std::chrono::steady_clock;
constexpr bool kOwnershipLock=true;
constexpr bool kEquippedCostumeOnly=true;
constexpr auto kWorld="Lens.Gameplay.Modules.Azur.AzurWorld";constexpr auto kTable="Azur.Gameplay.Table.";
struct LookSettings{bool enabled{},skinTone{true},shoes{true},kimono{true},garmentVisible{true},bowVisible{true};std::array<float,5> opacity{100,100,100,100,100};};
void to_json(Json& j,const LookSettings& v){j=Json{{"enabled",v.enabled},{"skinTone",v.skinTone},{"shoes",v.shoes},{"kimono",v.kimono},{"garmentVisible",v.garmentVisible},{"bowVisible",v.bowVisible},{"opacity",v.opacity}};}
void from_json(const Json& j,LookSettings& v){v=LookSettings{};v.enabled=j.value("enabled",false);v.skinTone=j.value("skinTone",true);v.shoes=j.value("shoes",true);const bool legacyKimono=j.value("kimono",true);v.kimono=legacyKimono;v.garmentVisible=j.value("garmentVisible",legacyKimono);v.bowVisible=j.value("bowVisible",legacyKimono);if(j.contains("opacity")){const auto& a=j.at("opacity");for(std::size_t i=0;i<std::min(a.size(),v.opacity.size());++i)v.opacity[i]=a.at(i).get<float>();}}
struct Settings{bool enabled{true},interfaceModels{true},inertiaEnabled{true};std::map<std::string,LookSettings> looks;};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings,enabled,interfaceModels,inertiaEnabled,looks)
struct Outfit{std::string key,characterKey,character,outfitKey,outfit;int hero{},unit{};std::vector<int> groups;bool native{},allowSameUnit{},skinControl{true};int item{};bool generalFree{};};
struct ProfileJob {int unit{};std::filesystem::path garment,partition,skin;std::atomic<int> phase{};special_dorm::GarmentProfile garmentData;special_dorm::PartitionProfile partitionData;special_dorm::SkinProfile skinData;std::string error;};
struct InterfaceSource {special_dorm::ManagedRef object;special_dorm::RetargetSpec spec;special_dorm::ManagedRef owner,visibility;};
struct HeroRow{int hero{},worldUnit{},dormUnit{};};
struct DormLook{std::string key,character;int hero{},unit{},item{};std::size_t ownership{};bool generalFree{};};
struct DormCatalog{std::vector<DormLook> looks;};
struct UiLabels {
 std::array<std::string,2> section;
 std::string enabled,tone,shoes,kimono,garmentVisible,bowVisible;
 std::array<std::string,5> opacity;
};
struct UiEdits {Settings requested,activated;std::uint64_t revision{},applyRevision{};};
struct UiStatus {std::array<char,4096> error{},detail{};};
struct Context{
 explicit Context(const CabbirdHostApiV1* host):text(host){}Localizer text;ConfigStore config;
 std::vector<Outfit> outfits;special_dorm::DisplayRetarget retarget;special_dorm::MeshPartitions partitions;special_dorm::OpacitySupport opacity;special_dorm::SplitOpacitySupport splitOpacity;
 std::map<int,std::unique_ptr<special_dorm::SkinToneSupport>> skins;std::map<int,std::unique_ptr<ProfileJob>> profiles;native::Cache metadata;
 std::map<int,special_dorm::ManagedRef> equippedDisplays;int storeClothingIdCache{};
 special_dorm::OwnershipSupport ownership;std::vector<DormLook> dormLooks;special_dorm::UiMailbox<DormCatalog> catalog;Clock::time_point nextCatalog{},nextRegion{};std::size_t storeOwnership{};
 special_dorm::ManagedRef localPlayer;std::vector<InterfaceSource> interfaces;Clock::time_point nextInterfaceScan{};const CabbirdSchedulerServiceV1* scheduler{};
 const CabbirdCoreServiceV1* core{};const CabbirdIl2CppServiceV2* il2cpp{};const CabbirdUnityPlayerServiceV1* player{};const CabbirdWindowServiceV1* windows{};const CabbirdGameLifecycleServiceV1* lifecycle{};
 CabbirdGenerationHandleV1 window{},cleanup{};std::atomic_bool running{},armed{},dirty{},rebuild{},appearanceDirty{};bool appliedOnce{},migratedSettings{};special_dorm::RegionReload region;
 // settings / labels / expansion belong to Render; requested / applied belong to Game.
 Settings settings,requested,applied;
 std::vector<UiLabels> labels;std::set<std::string> expanded;
 std::array<std::string,2> globalTitles,troubleshootingTitles;
 std::string troubleshootingText;
 bool troubleshootingExpanded{};
 std::array<std::string,4> globalLabels;
 bool globalExpanded{true};
 std::array<std::array<std::string,2>,2> categoryTitles;std::array<bool,2> categoryExpanded{true,true};
 special_dorm::UiMailbox<UiEdits> edits;
 Settings activation;
 special_dorm::UiMailbox<UiStatus> status;
 std::uint64_t uiRevision{},uiApplyRevision{},processedRevision{},processedApplyRevision{};
 std::string error,detail;Clock::time_point next{};std::uint64_t ownershipRevision{};
};
Object* Call(special_dorm::Runtime& r, Object* object, const char* method, const char* result,
             std::initializer_list<std::string_view> parameters = {}, std::initializer_list<void*> args = {}) {
    native::Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}
Object* Row(special_dorm::Runtime& r, const std::string& table, std::int32_t id) {
    if (id <= 0) return nullptr;
    bool errors{};
    auto* row = r.Invoke(r.Method(kTable + table + "Table", "GetData", kTable + table, {"System.Int32", "System.Boolean"}, true),
        nullptr, {&id, &errors});
    return row && r.Read<std::int32_t>(row, "rowOffset", "System.Int32") > 0 ? row : nullptr;
}
int Int(special_dorm::Runtime& r, Object* object, const char* getter) {
    return object ? r.Value<std::int32_t>(Call(r, object, getter, "System.Int32")) : 0;
}


// Discovery and synchronized scene-item ownership are adapted from PR #255,
// 3df0e972e0d82744120fbea273e1c293765a270c (AGPL-3.0-only).
void DiscoverDormLooks(special_dorm::Runtime& r,Context& c){
 auto* manager=r.Invoke(r.Method(kWorld,"get_playerMgr","Azur.Gameplay.PlayerModule.PlayerManager",{},true));
 auto* mine=manager?Call(r,manager,"get_myPlayerData","Azur.Gameplay.PlayerModule.MyPlayerData"):nullptr;
 if(!mine)return;auto player=r.Value<std::uint32_t>(Call(r,manager,"get_myPlayerId","System.UInt32"));if(!player)return;
 auto* store=r.Ref(mine,"heroData","Azur.Gameplay.PlayerModule.HeroStore");if(!store)return;
 auto* heroes=Call(r,store,"GetAllHero","System.Collections.Generic.Dictionary<System.UInt64,Azur.Gameplay.PlayerModule.HeroData>");
 auto* heroManager=r.Invoke(r.Method(kWorld,"get_heroMgr","Azur.Gameplay.PlayerModule.HeroManager",{},true));
 const auto* owner=r.Method("Lens.Gameplay.UI.Util.DataUtil","GetUuid2PlayerId","System.Int64",{"System.UInt64"},true);
 std::vector<DormLook> looks;std::set<int> seen;
 for(auto* hero:r.Items(Call(r,heroes,"get_Values","@ref"),256)){
  auto guid=r.Read<std::uint64_t>(hero,"guid","System.UInt64");if(r.Value<std::int64_t>(r.Invoke(owner,nullptr,{&guid}))!=player)continue;
  int heroId=r.Read<int>(hero,"configId","System.Int32");if(!seen.insert(heroId).second)continue;auto* scene=Row(r,"TDHomeDormScene",heroId);if(!scene)continue;
  const int ordinary=Int(r,Row(r,"TDWorldSpawner",Int(r,scene,"get_heroDefaultPajamaSpawnerId")),"get_resourceId");if(!ordinary)continue;
  auto* mapping=Call(r,scene,"get_PajamasItemId2SpawnerIdDic","System.Collections.ObjectModel.ReadOnlyDictionary<System.Int32,System.Int32>");
  auto character=heroManager?r.View().ReadString(Call(r,heroManager,"GetHeroNameWithDefault","System.String",{"System.UInt64","System.Int32"},{&guid,&heroId})).value_or(""):std::string{};
  for(auto* value:r.Keys(mapping,64)){int item=r.Value<int>(value);if(item<=0)continue;int spawner=r.Value<int>(Call(r,mapping,"get_Item","System.Int32",{"System.Int32"},{&item}));int unit=Int(r,Row(r,"TDWorldSpawner",spawner),"get_resourceId");if(unit<=0||unit==ordinary)continue;
   auto tuned=std::find_if(c.outfits.begin(),c.outfits.end(),[&](const auto& o){return o.hero==heroId&&o.unit==unit&&o.item==item&&o.key!="chiyo-crimson";});
   std::string key=tuned!=c.outfits.end()?tuned->key:"dorm-"+std::to_string(heroId)+"-"+std::to_string(item);
   auto index=c.ownership.Register({heroId,unit,item,false,key});const bool generalFree=std::any_of(c.outfits.begin(),c.outfits.end(),[&](const auto& o){return o.hero==heroId&&o.generalFree;});looks.push_back({std::move(key),character,heroId,unit,item,index,generalFree});
  }
 }
 std::sort(looks.begin(),looks.end(),[](const auto& a,const auto& b){return a.key<b.key;});c.dormLooks=std::move(looks);c.catalog.Write().looks=c.dormLooks;c.catalog.Publish();
}
bool Allowed(const Context& c,const std::string& key){return c.ownership.OwnedKey(key);}
std::vector<HeroRow> ReadSelected(special_dorm::Runtime& r,const Context& c,const Settings& settings){
 if(!settings.enabled)return {};std::map<int,int> selected;
 for(const auto& look:c.dormLooks){auto it=settings.looks.find(look.key);if(it!=settings.looks.end()&&it->second.enabled&&Allowed(c,look.key))selected.try_emplace(look.hero,look.unit);}
 auto paid=settings.looks.find("chiyo-crimson");if(paid!=settings.looks.end()&&paid->second.enabled&&Allowed(c,"chiyo-crimson"))selected[104001]=104045;
 if(selected.empty())return {};
 auto* players=r.Invoke(r.Method(kWorld,"get_playerMgr","Azur.Gameplay.PlayerModule.PlayerManager",{},true));auto* mine=players?Call(r,players,"get_myPlayerData","Azur.Gameplay.PlayerModule.MyPlayerData"):nullptr;native::Require(mine,"Player data is not ready");
 auto playerId=r.Value<std::uint32_t>(Call(r,players,"get_myPlayerId","System.UInt32"));auto* store=r.Ref(mine,"heroData","Azur.Gameplay.PlayerModule.HeroStore");auto* all=Call(r,store,"GetAllHero","System.Collections.Generic.Dictionary<System.UInt64,Azur.Gameplay.PlayerModule.HeroData>");std::vector<HeroRow> rows;
 const auto* owner=r.Method("Lens.Gameplay.UI.Util.DataUtil","GetUuid2PlayerId","System.Int64",{"System.UInt64"},true);
 for(auto* hero:r.Items(Call(r,all,"get_Values","@ref"),256)){
  auto guid=r.Read<std::uint64_t>(hero,"guid","System.UInt64");if(r.Value<std::int64_t>(r.Invoke(owner,nullptr,{&guid}))!=playerId)continue;
  int id=r.Read<int>(hero,"configId","System.Int32");auto target=selected.find(id);if(target==selected.end())continue;
  int clothing=r.Read<int>(hero,"clothingId","System.Int32");int unit=Int(r,Row(r,"TDHeroClothing",clothing>0?clothing:id),"get_unitId");
  if constexpr(kEquippedCostumeOnly){if(target->second==104045&&unit!=104045)continue;}
  if constexpr(kOwnershipLock){if(target->second!=104045&&unit!=Int(r,Row(r,"TDHeroClothing",id),"get_unitId"))continue;}
  if(unit>0&&(unit!=target->second||target->second==104045))rows.push_back({id,unit,target->second});
 }return rows;
}
std::string UnitPath(special_dorm::Runtime& r,int unit,bool preview) {
    auto* row=Row(r,"TDUnit",unit);
    native::Require(row!=nullptr,"Model unit is not ready");
    const auto paths=r.Items(Call(r,row,"get_model","System.String[]"),16);
    native::Require(!paths.empty(),"Model path is not ready");
    auto path=r.View().ReadString(paths.front()).value_or("");
    native::Require(!path.empty(),"Model path is empty");
    if(!path.starts_with("Assets/"))path="Assets/ResourcesAssets/"+path;
    if(preview) {
        const auto leaf=special_dorm::LeafName(path);
        const auto pv="Assets/Program/Avatar/PV/Prefab/"+leaf;
        auto* symbol=r.Invoke(r.Method("Azur.Core.MMap.VString","AssetPathToExistedVString","Azur.Core.MMap.VString",{"System.String"},true),nullptr,{r.String(pv)});
        if(r.Read<int>(symbol,"<key>k__BackingField","System.Int32")>0)path=pv;
    }
    return path;
}
std::string PrefabName(const std::string& path) {
    auto name=special_dorm::LeafName(path);
    native::Require(name.ends_with(".prefab")&&name.size()>7,"Unexpected model prefab path");
    name.resize(name.size()-7);return name;
}
bool StorePartLoaded(special_dorm::Runtime& r,Object* avatar){return special_dorm::StoreClothingPart(r,avatar)!=nullptr;}

std::vector<special_dorm::RetargetSpec> FindSources(special_dorm::Runtime& r,Context& c,const Settings& settings,const std::vector<HeroRow>& rows,const std::set<Object*>& owned) {
    std::vector<special_dorm::RetargetSpec> result;
    if(!settings.enabled)return result;
    std::map<int,const HeroRow*> selected;
    for(const auto& row:rows)selected[row.hero]=&row;
    if(selected.empty())return result;
    auto* players=r.Invoke(r.Method(kWorld,"get_playerMgr","Azur.Gameplay.PlayerModule.PlayerManager",{},true));
    auto* mine=Call(r,players,"get_myPlayerData","Azur.Gameplay.PlayerModule.MyPlayerData");
    if(c.localPlayer.Get(r)!=mine)c.localPlayer=special_dorm::ManagedRef(r,mine);
    auto* mount=r.Ref(mine,"mountData");auto* riderHandle=mount?Call(r,mount,"GetRiderEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle"):nullptr;
    auto* riderEntity=riderHandle?Call(r,riderHandle,"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"):nullptr;
    for(auto* formation:r.Items(r.Ref(mine,"formationHeroes"),16)) {
        auto* create=r.Ref(formation,"createData");
        if(!create)continue;
        const auto hero=r.Read<int>(create,"heroConfigId","System.Int32");
        const auto found=selected.find(hero);if(found==selected.end())continue;
        auto* handle=Call(r,formation,"GetHeroEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle");
        auto* entity=handle?Call(r,handle,"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"):nullptr;
        // A mount can display a separate rider entity instead of the parked formation avatar.
        for(auto* sourceEntity:std::array<Object*,2>{riderEntity,entity}){
        entity=sourceEntity;if(!entity)continue;
        auto* entityData=r.Ref(entity,"data");
        auto* transform=Call(r,entityData,"get_transform","Lens.Gameplay.Modules.BigWorld.RelativeTransform");
        auto* go=transform?Call(r,transform,"get_gameObject","UnityEngine.GameObject"):nullptr;
        if(!special_dorm::Alive(r,go))continue;
        bool inactive=true;
        auto* avatars=Call(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},
            {r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
        const auto source=UnitPath(r,found->second->worldUnit,false),target=UnitPath(r,found->second->dormUnit,false);
        const auto name=PrefabName(source);
        for(auto* avatar:r.Items(avatars,32)) {
            if(owned.contains(avatar))continue;
            const auto actual=r.View().ReadString(Call(r,avatar,"get_name","System.String")).value_or("");
            const bool equippedPaid=found->second->dormUnit==104045&&StorePartLoaded(r,avatar);
            if(actual!=name && actual!=name+"(Clone)"&&!equippedPaid)continue;
            result.push_back({Int(r,formation,"get_index"),hero,found->second->dormUnit,avatar,equippedPaid?target:source,target,
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(entityData))});break;
        }
        if(!result.empty()&&result.back().slot==Int(r,formation,"get_index"))break;
        }
    }
    if(settings.interfaceModels) {
        const auto now=Clock::now();
        if(now<c.nextInterfaceScan){
            for(auto& cached:c.interfaces){auto spec=cached.spec;spec.source=cached.object.Get(r);
                if(!special_dorm::Alive(r,spec.source)||owned.contains(spec.source)||(!selected.contains(spec.hero)||selected.at(spec.hero)->dormUnit!=spec.unit))continue;
                if(cached.visibility&&!r.Value<bool>(Call(r,cached.visibility.Get(r),"get_bShow","System.Boolean")))continue;
                if(cached.owner){auto* owner=cached.owner.Get(r);if(!special_dorm::Alive(r,owner)||!r.Value<bool>(Call(r,owner,"get_activeInHierarchy","System.Boolean")))continue;}
                auto* go=Call(r,spec.source,"get_gameObject","UnityEngine.GameObject");
                if(r.Value<bool>(Call(r,go,"get_activeInHierarchy","System.Boolean"))){std::erase_if(result,[&](const auto& v){return v.source==spec.source;});result.push_back(std::move(spec));}
            }
            return result;
        }
        c.nextInterfaceScan=now+std::chrono::milliseconds(1500);c.interfaces.clear();
        bool inactive=false;
        // UI scenes are managed UIEntity objects, not Unity components. Read the
        // game's existing registry rather than asking Unity to scan for this type.
        auto* uiEntities=r.Static<Object*>(r.Field("Azur.Gameplay.UI.UIEntityRegistry","m_entityMap","System.Collections.Generic.HashSet<Azur.Gameplay.UI.IUIEntity>",true));
        auto* sceneType=r.Class("Azur.Gameplay.UI.UISceneModule");auto* multiType=r.Class("Lens.Gameplay.UI.ModuleMultiUIScene");
        auto* pageType=r.Class("Azur.Gameplay.UI.Page");auto* teamPageType=r.Class("Lens.Gameplay.UI.PageMultiTeamFormation");
        std::vector<std::pair<Object*,Object*>> scenes;
        auto addScene=[&](Object* scene,Object* visibility){if(!scene||!r.Value<bool>(Call(r,visibility,"get_bShow","System.Boolean")))return;
            auto existing=std::find_if(scenes.begin(),scenes.end(),[&](const auto& row){return row.first==scene;});if(existing==scenes.end())scenes.emplace_back(scene,visibility);else if(r.Is(visibility,pageType))existing->second=visibility;
        };
        for(auto* entity:r.Items(uiEntities,2048)){
            if(r.Is(entity,sceneType)){
                auto* visibility=entity;auto* parent=Call(r,entity,"get_parent","Azur.Gameplay.UI.IUIEntity");
                for(int depth=0;parent&&depth<16;++depth){if(r.Is(parent,pageType)){visibility=parent;break;}parent=Call(r,parent,"get_parent","Azur.Gameplay.UI.IUIEntity");}
                addScene(entity,visibility);
            }
            // Static preview modules are owned by their visible page and may not
            // use the standalone UISceneModule.bShow flag or registry entry.
            if(r.Is(entity,teamPageType))addScene(r.Ref(entity,"m_ModuleHeroShow","Lens.Gameplay.UI.ModuleMultiUIScene"),entity);
        }
        for(const auto& [scene,visibility]:scenes){
            auto* sceneRoot=Call(r,scene,"get_modelRoot","UnityEngine.Transform");if(!special_dorm::Alive(r,sceneRoot))sceneRoot=Call(r,scene,"get_sceneRoot","UnityEngine.Transform");
            Object* owner=r.Is(visibility,pageType)?Call(r,visibility,"get_gameObject","UnityEngine.GameObject"):nullptr;
            if(!special_dorm::Alive(r,owner)&&special_dorm::Alive(r,sceneRoot))owner=Call(r,sceneRoot,"get_gameObject","UnityEngine.GameObject");
            if(!special_dorm::Alive(r,owner))continue;
            auto add=[&](Object* avatar,int hero,const HeroRow& row){
                if(owned.contains(avatar)||std::any_of(result.begin(),result.end(),[&](const auto& v){return v.slot<0&&v.source==avatar;}))return;
                special_dorm::RetargetSpec spec{-std::abs(Int(r,avatar,"GetInstanceID"))-32,hero,row.dormUnit,avatar,UnitPath(r,row.worldUnit,true),UnitPath(r,row.dormUnit,true)};
                std::erase_if(result,[&](const auto& v){return v.source==avatar;});c.interfaces.push_back({special_dorm::ManagedRef(r,avatar),spec,special_dorm::ManagedRef(r,owner),special_dorm::ManagedRef(r,visibility)});result.push_back(std::move(spec));
            };
            if(r.Is(scene,multiType))for(const auto& [hero,row]:selected){int id=hero;Object* model{};
                if(!r.Value<bool>(Call(r,scene,"TryGetHeroGameObject","System.Boolean",{"System.Int32","UnityEngine.GameObject&"},{&id,&model}))||!special_dorm::Alive(r,model))continue;
                auto* list=Call(r,model,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
                for(auto* avatar:r.Items(list,16))if(!owned.contains(avatar)){add(avatar,hero,*row);break;}
            }
            auto* scanRoot=special_dorm::Alive(r,sceneRoot)?Call(r,sceneRoot,"get_gameObject","UnityEngine.GameObject"):owner;
            auto* list=Call(r,scanRoot,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
            for(auto* avatar:r.Items(list,128)){if(owned.contains(avatar))continue;auto name=r.View().ReadString(Call(r,avatar,"get_name","System.String")).value_or("");
                for(const auto& [hero,row]:selected){auto expected=PrefabName(UnitPath(r,row->worldUnit,true));if(name==expected||name==expected+"(Clone)"){add(avatar,hero,*row);break;}}
            }
        }
        auto* avatars=r.Invoke(r.Method("UnityEngine.Object","FindObjectsOfType","UnityEngine.Object[]",{"System.Type","System.Boolean"},true),nullptr,
            {r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
        for(auto* avatar:r.Items(avatars,512)) {
            if(owned.contains(avatar))continue;
            if(Int(r,avatar,"get_entityId")>0)continue;
            if(std::any_of(result.begin(),result.end(),[&](const auto& s){return s.source==avatar;}))continue;
            const auto actual=r.View().ReadString(Call(r,avatar,"get_name","System.String")).value_or("");
            for(const auto& [hero,row]:selected) {
                const auto source=UnitPath(r,row->worldUnit,true),name=PrefabName(source);
                if(actual!=name && actual!=name+"(Clone)")continue;
                special_dorm::RetargetSpec spec{-std::abs(Int(r,avatar,"GetInstanceID"))-32,hero,row->dormUnit,avatar,source,UnitPath(r,row->dormUnit,true)};
                c.interfaces.push_back({special_dorm::ManagedRef(r,avatar),spec,{}, {}});result.push_back(std::move(spec));break;
            }
        }
    }
    return result;
}

void Log(Context& c,std::uint32_t level,const std::string& message){c.core->log(c.core->user,level,cabbird::sdk::StringView(message));}
void PublishStatus(Context& c){
 auto& next=c.status.Write();
 auto copy=[&](auto& buffer,const std::string& message){
  if(message.empty()){buffer[0]='\0';return;}
  std::string_view args[]{message};
  const auto localized=c.text.Format("state.error","Error: {0}",args);
  std::snprintf(buffer.data(),buffer.size(),"%s",localized.c_str());
 };
 copy(next.error,c.error);copy(next.detail,c.detail);c.status.Publish();
}
void Fail(Context& c,const std::string& message){if(c.error==message)return;c.error=message;PublishStatus(c);Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,message);}
void Snapshot(Context& c){std::string detail=c.retarget.error;if(!c.partitions.error.empty())detail+="\n"+c.partitions.error;if(!c.opacity.error.empty())detail+="\n"+c.opacity.error;if(!c.splitOpacity.error.empty())detail+="\n"+c.splitOpacity.error;for(const auto& [unit,skin]:c.skins)if(!skin->error.empty())detail+="\n"+std::to_string(unit)+": "+skin->error;if(c.detail!=detail){c.detail=detail;PublishStatus(c);if(!detail.empty())Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,detail);}}
void ConsumeEdits(Context& c){
 if(!c.edits.Receive())return;
 const auto& edit=c.edits.Read();
 c.requested=edit.requested;
 if(edit.revision!=c.processedRevision){c.config.Queue(Json(c.requested));c.processedRevision=edit.revision;}
 if(edit.applyRevision!=c.processedApplyRevision){
  c.processedApplyRevision=edit.applyRevision;
  c.applied=edit.activated;
  for(auto& [unit,job]:c.profiles)if(job->phase.load(std::memory_order_acquire)==3){job->error.clear();job->phase.store(0,std::memory_order_release);}
  c.appliedOnce=true;c.armed.store(true);c.rebuild.store(true);c.dirty.store(true);
 }
 // Appearance edits remain live; a selection changed after Apply waits for the next click.
 for(const auto& [key,look]:c.requested.looks){c.applied.looks[key].opacity=look.opacity;c.applied.looks[key].skinTone=look.skinTone;c.applied.looks[key].kimono=look.kimono;c.applied.looks[key].garmentVisible=look.garmentVisible;c.applied.looks[key].bowVisible=look.bowVisible;if(c.applied.looks[key].shoes!=look.shoes){c.applied.looks[key].shoes=look.shoes;c.dirty.store(true);}}
 c.appearanceDirty.store(true);
}
void ClearAppearance(Context& c,special_dorm::Runtime& r){special_dorm::CleanupBatch cleanup;for(auto& [unit,skin]:c.skins)cleanup.Step([&]{skin->Clear(r);});cleanup.Step([&]{c.splitOpacity.Clear(r);});cleanup.Step([&]{c.opacity.Clear(r);});cleanup.Step([&]{c.partitions.Clear(r);});cleanup.Finish();}
void ApplyAppearance(Context& c,special_dorm::Runtime& r,const Settings& settings){
 try{auto displays=c.retarget.Displays(r);auto paid=settings.looks.find("chiyo-crimson");const bool layeredOpacity=settings.enabled&&paid!=settings.looks.end()&&paid->second.enabled&&Allowed(c,"chiyo-crimson");if(layeredOpacity)for(auto& [slot,ref]:c.equippedDisplays)if(auto* avatar=ref.Get(r);special_dorm::Alive(r,avatar))displays.emplace(slot,std::make_pair(avatar,104045));c.partitions.Update(r,displays,[&]{c.opacity.Clear(r);});std::map<int,std::array<float,5>> levels;
 for(const auto& outfit:c.outfits){auto it=settings.looks.find(outfit.key);if(it==settings.looks.end())continue;auto appearance=it->second.opacity;if(outfit.key=="chiyo-crimson")appearance[1]=100.f;if(outfit.key=="chiyo")appearance[2]=appearance[3];if(outfit.native){appearance[0]=it->second.shoes?100.f:0.f;appearance[4]=it->second.shoes?appearance[3]:0.f;}levels[outfit.unit]=appearance;auto skin=c.skins.find(outfit.unit);if(skin!=c.skins.end()){auto toneLevels=appearance;if(outfit.native){toneLevels.fill(0);toneLevels[1]=it->second.shoes?0.f:appearance[3];}skin->second->Update(r,displays,it->second.skinTone,toneLevels);}}
 if(layeredOpacity){c.opacity.Update(r,displays,levels,true);c.splitOpacity.Update(r,displays,true,paid->second.garmentVisible?100.f:0.f,paid->second.bowVisible?100.f:0.f);}else{c.splitOpacity.Clear(r);c.opacity.Update(r,displays,levels,false);}
 }catch(...){auto failure=std::current_exception();special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Clear(r);});try{cleanup.Finish();}catch(...){Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,"Appearance rollback requires cleanup retry");}c.armed.store(false);std::rethrow_exception(failure);}
}
// Worker owns parsing; a release/acquire phase publishes only compact C++ data.
// Host scheduler leases are drained before Stop/Unload, as for ConfigSaveQueue.
void CABBIRD_CALL LoadOutfitRules(void* raw,CabbirdGenerationHandleV1)noexcept{
 auto& job=*static_cast<ProfileJob*>(raw);
 try{auto read=[&](const std::filesystem::path& path){std::ifstream file(path,std::ios::binary);native::Require(bool(file),"Outfit rule file unavailable: "+path.filename().string());auto data=Json::from_cbor(file);native::Require(data.value("schemaVersion",0)==1&&data.at("unit").get<int>()==job.unit,"Outfit rule schema/unit differs from selected outfit");return data;};
  job.garmentData=special_dorm::GarmentProfile::Parse(read(job.garment));
  job.partitionData=special_dorm::PartitionProfile::Parse(read(job.partition));
  job.skinData=special_dorm::SkinProfile::Parse(read(job.skin));job.phase.store(2,std::memory_order_release);
 }catch(const std::exception& e){job.error=e.what();job.phase.store(3,std::memory_order_release);}catch(...){job.error="Outfit rules could not be loaded";job.phase.store(3,std::memory_order_release);}
}
bool EnsureProfiles(Context& c){bool ready=true;if(!c.applied.enabled)return true;
 for(const auto& outfit:c.outfits){auto look=c.applied.looks.find(outfit.key);if(look==c.applied.looks.end()||!look->second.enabled)continue;if(!Allowed(c,outfit.key))continue;auto profile=c.profiles.find(outfit.unit);if(profile==c.profiles.end())continue;auto& job=*profile->second;int phase=job.phase.load(std::memory_order_acquire);
  if(phase==0){job.phase.store(1,std::memory_order_release);CabbirdGenerationHandleV1 task{};auto status=c.scheduler->schedule(c.scheduler->user,0,LoadOutfitRules,&job,&task);if(!Succeeded(status)||!task.id){job.phase.store(0,std::memory_order_release);Fail(c,"Could not schedule outfit rule loading");}ready=false;}
  else if(phase==1)ready=false;
  else if(phase==3){Fail(c,job.error);ready=false;}
  else if(phase==2){c.retarget.garmentProfiles[outfit.unit]=std::move(job.garmentData);c.partitions.profiles[outfit.unit]=std::move(job.partitionData);auto skin=std::make_unique<special_dorm::SkinToneSupport>();skin->profile=std::move(job.skinData);c.skins[outfit.unit]=std::move(skin);job.phase.store(4,std::memory_order_release);}
 }
 return ready;
}
void DropInactiveProfiles(Context& c){
 if(c.retarget.Count()||c.partitions.Count()||c.opacity.Count()||c.splitOpacity.Count())return;for(const auto& [id,skin]:c.skins)if(skin->Count())return;
 c.retarget.garmentProfiles.clear();c.partitions.profiles.clear();c.skins.clear();
 for(auto& [id,ptr]:c.profiles){auto& job=*ptr;int phase=job.phase.load(std::memory_order_acquire);if(phase==2||phase==4){job.garmentData={};job.partitionData={};job.skinData={};job.phase.store(0,std::memory_order_release);}}
 c.interfaces.clear();c.nextInterfaceScan={};
}
CabbirdStatusV1 CABBIRD_CALL AppearanceWork(void* raw,const CabbirdIl2CppApiV2* api)noexcept{
 auto& c=*static_cast<Context*>(raw);try{native::Require(api,"Game runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);const auto& settings=c.applied;ApplyAppearance(c,r,settings);Snapshot(c);return Ok();}catch(const std::exception& e){Fail(c,e.what());return Status(CABBIRD_STATUS_V1_FAILED);}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL RegionWork(void* raw,const CabbirdIl2CppApiV2* api)noexcept{
 auto& c=*static_cast<Context*>(raw);try{native::Require(api,"Region runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);
 auto* scene=r.Invoke(r.Method("UnityEngine.SceneManagement.SceneManager","GetActiveScene","UnityEngine.SceneManagement.Scene",{},true));
 if(!scene||!r.Value<bool>(Call(r,scene,"get_isLoaded","System.Boolean")))return Ok();
 auto* proxy=r.Invoke(r.Method(kWorld,"get_proxyCenter","Azur.Gameplay.World.Proxy.ProxyManager",{},true));if(!proxy)return Ok();
 const int world=Int(r,proxy,"get_curWorldId");if(world<=0)return Ok();const int handle=Int(r,scene,"get_handle");
 if(c.region.Observe(true,handle,world)){
  c.armed.store(true);c.rebuild.store(true);c.dirty.store(true);c.next={};
  Log(c,CABBIRD_CORE_LOG_LEVEL_V1_INFO,"World/scene changed: reload applied appearances once");
 }
 return Ok();}catch(const std::exception& e){Fail(c,e.what());return Status(CABBIRD_STATUS_V1_UNAVAILABLE);}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Work(void* raw,const CabbirdIl2CppApiV2* api)noexcept{auto& c=*static_cast<Context*>(raw);try{
 native::Require(api,"Game runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);const auto& settings=c.applied;
 const bool explicitRebuild=c.rebuild.load();
 if(explicitRebuild){special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Clear(r);});cleanup.Finish();c.interfaces.clear();c.nextInterfaceScan={};c.equippedDisplays.clear();c.rebuild.store(false);}
 auto rows=ReadSelected(r,c,settings);auto wanted=FindSources(r,c,settings,rows,c.retarget.OwnedAvatars(r));std::map<int,special_dorm::ManagedRef> equipped;int directSlot=std::numeric_limits<int>::min();
 // Existing paid models remain owned and animated by the game. Never duplicate
 // them, including when another local wardrobe plugin selected this costume.
 std::erase_if(wanted,[&](const auto& spec){if(spec.unit!=104045)return false;equipped.emplace(directSlot++,special_dorm::ManagedRef(r,spec.source));return true;});
 c.retarget.inertiaEnabled=settings.inertiaEnabled;c.retarget.Reconcile(r,wanted);c.equippedDisplays=std::move(equipped);c.retarget.Tick(r);
 ApplyAppearance(c,r,settings);if(!settings.enabled)DropInactiveProfiles(c);if(!c.error.empty()){c.error.clear();PublishStatus(c);}Snapshot(c);return Ok();
 }catch(const std::exception& ex){Fail(c,ex.what());return Status(CABBIRD_STATUS_V1_UNAVAILABLE);}catch(...){Fail(c,"Special dorm display update failed");return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL CatalogWork(void* raw,const CabbirdIl2CppApiV2* api)noexcept{auto& c=*static_cast<Context*>(raw);try{
 native::Require(api,"Catalog runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);DiscoverDormLooks(r,c);
 if constexpr(kOwnershipLock){c.ownership.Poll(r);auto revision=c.ownership.Revision();if(revision!=c.ownershipRevision){c.ownershipRevision=revision;c.dirty.store(true);}}
 return Ok();}catch(const std::exception& e){Fail(c,e.what());return Status(CABBIRD_STATUS_V1_UNAVAILABLE);}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
void CABBIRD_CALL Update(void* raw,double)noexcept{auto& c=*static_cast<Context*>(raw);try{
 if(!c.running.load())return;ConsumeEdits(c);if(Clock::now()>=c.nextCatalog){c.nextCatalog=Clock::now()+std::chrono::milliseconds(1500);static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,CatalogWork,&c));}const auto player=ReadPlayer(c.player);
 const bool selected=c.applied.enabled&&std::any_of(c.applied.looks.begin(),c.applied.looks.end(),[](const auto& look){return look.second.enabled;});
 if(c.appliedOnce&&selected&&PlayerValid(player)&&Clock::now()>=c.nextRegion){
  c.nextRegion=Clock::now()+std::chrono::milliseconds(100);
  static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,RegionWork,&c));
 }
 if(!c.armed.load())return;
 if(!selected&&!c.rebuild.load()&&!c.retarget.Count()&&c.equippedDisplays.empty()&&!c.partitions.Count()&&!c.opacity.Count()&&!c.splitOpacity.Count()){c.appearanceDirty.store(false);DropInactiveProfiles(c);return;}
 if(!PlayerValid(player)&&!c.applied.interfaceModels)return;
 if(!EnsureProfiles(c))return;
 if(c.appearanceDirty.exchange(false)&&!(c.rebuild.load()&&c.dirty.load())&&(c.retarget.Count()||!c.equippedDisplays.empty()))static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,AppearanceWork,&c));
 auto now=Clock::now();if(!c.dirty.exchange(false)&&!c.retarget.BindingDirty()&&now<c.next)return;c.next=now+std::chrono::milliseconds(c.retarget.Pending()?100:1500);
 static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,Work,&c));
 }catch(const std::exception& e){Fail(c,e.what());}catch(...){}}
void SectionInset(const CabbirdUiServiceV1* ui,float x){
 if(ui->struct_size>=offsetof(CabbirdUiServiceV1,set_cursor_pos_x)+sizeof(ui->set_cursor_pos_x)&&ui->set_cursor_pos_x)ui->set_cursor_pos_x(ui->user,x);
}
bool Section(const CabbirdUiServiceV1* ui,const std::array<std::string,2>& titles,bool open,bool nested=false){
 if(!nested&&ui->struct_size>=offsetof(CabbirdUiServiceV1,separator)+sizeof(ui->separator)&&ui->separator)ui->separator(ui->user);
 if(nested)SectionInset(ui,20.f);
 // Zero height lets the host fit the current font and theme frame padding.
 if(ui->button(ui->user,cabbird::sdk::StringView(titles[open?1:0]),-1,0.f))open=!open;
 return open;
}
void CABBIRD_CALL Draw(void* raw,const CabbirdUiServiceV1* ui)noexcept{auto& c=*static_cast<Context*>(raw);try{
 constexpr auto required=offsetof(CabbirdUiServiceV1,slider_float)+sizeof(ui->slider_float);
 if(!ui||ui->struct_size<required||!ui->button||!ui->checkbox||!ui->slider_float||!ui->text)return;
 WindowFrame frame(c.windows,c.window);if(!frame)return;using cabbird::sdk::StringView;
 auto& settings=c.settings;
 bool apply=ui->button(ui->user,StringView(c.globalLabels[0]),-1,0)!=0,changed=false;
 c.status.Receive();const auto& status=c.status.Read();
 if(status.error[0])ui->text(ui->user,StringView(status.error.data()));
 if(status.detail[0])ui->text(ui->user,StringView(status.detail.data()));
 c.troubleshootingExpanded=Section(ui,c.troubleshootingTitles,c.troubleshootingExpanded);
 if(c.troubleshootingExpanded){
  if(ui->struct_size>=offsetof(CabbirdUiServiceV1,text_wrapped)+sizeof(ui->text_wrapped)&&ui->text_wrapped)ui->text_wrapped(ui->user,StringView(c.troubleshootingText));
  else ui->text(ui->user,StringView(c.troubleshootingText));
 }
 c.globalExpanded=Section(ui,c.globalTitles,c.globalExpanded);
 if(c.globalExpanded){
  int enabled=settings.enabled,interfaces=settings.interfaceModels,inertia=settings.inertiaEnabled;
  if(ui->checkbox(ui->user,StringView(c.globalLabels[1]),&enabled)){settings.enabled=enabled!=0;changed=true;}
  if(ui->checkbox(ui->user,StringView(c.globalLabels[2]),&interfaces)){settings.interfaceModels=interfaces!=0;changed=true;}
  if(ui->checkbox(ui->user,StringView(c.globalLabels[3]),&inertia)){settings.inertiaEnabled=inertia!=0;changed=true;}
 }
 c.catalog.Receive();const auto& catalog=c.catalog.Read().looks;
 auto drawLook=[&](const std::string& key,int hero,const std::string& character,std::size_t ownership,bool store){
  auto tuned=std::find_if(c.outfits.begin(),c.outfits.end(),[&](const auto& o){return o.key==key;});
  const UiLabels* labels=tuned==c.outfits.end()?nullptr:&c.labels[static_cast<std::size_t>(tuned-c.outfits.begin())];
  std::array<std::string,2> title;
  if(labels)title=labels->section;else{auto name=character;if(name.empty()){auto id=std::to_string(hero);std::string_view args[]{id};name=c.text.Format("character.id","Hero {0}",args);}auto look=c.text.Text("outfit.special","Exclusive dorm appearance");std::string_view args[]{name,look};auto text=c.text.Format("outfit.section","{0} - {1}",args);title={text+"  +###outfit-"+key,text+"  -###outfit-"+key};}
  if(!Section(ui,title,c.expanded.contains(key),true)){c.expanded.erase(key);return;}c.expanded.insert(key);
  if constexpr(kOwnershipLock){if(!c.ownership.Known(ownership)){SectionInset(ui,32.f);ui->text(ui->user,StringView(store?c.text.Text("outfit.awaiting-owned","Waiting for synchronized outfit ownership"):c.text.Text("outfit.open-dorm","Enter your own dorm to synchronize outfit ownership")));return;}if(!c.ownership.Owned(ownership)){SectionInset(ui,32.f);ui->text(ui->user,StringView(c.text.Text("outfit.requires-owned","The corresponding appearance has not been purchased and cannot be used")));return;}}
  auto& selected=settings.looks[key];int enabled=selected.enabled;auto enabledLabel=labels?labels->enabled:c.text.Text("outfit.enabled","Apply this outfit")+"###enabled-"+key;SectionInset(ui,32.f);
  if(ui->checkbox(ui->user,StringView(enabledLabel),&enabled)){selected.enabled=enabled!=0;changed=true;if(selected.enabled){for(const auto& other:catalog)if(other.hero==hero&&other.key!=key)settings.looks[other.key].enabled=false;if(hero==104001&&key!="chiyo-crimson")settings.looks["chiyo-crimson"].enabled=false;}}
  if(!labels)return;const auto& outfit=*tuned;
  if(store){if(outfit.key=="chiyo-crimson"){int garment=selected.garmentVisible;SectionInset(ui,32.f);if(ui->checkbox(ui->user,StringView(labels->garmentVisible),&garment)){selected.garmentVisible=garment!=0;changed=true;}int bow=selected.bowVisible;SectionInset(ui,32.f);if(ui->checkbox(ui->user,StringView(labels->bowVisible),&bow)){selected.bowVisible=bow!=0;changed=true;}}else{int kimono=selected.kimono;SectionInset(ui,32.f);if(ui->checkbox(ui->user,StringView(labels->kimono),&kimono)){selected.kimono=kimono!=0;changed=true;}}}
  for(int group:outfit.groups){float value=selected.opacity[group];SectionInset(ui,32.f);if(ui->slider_float(ui->user,StringView(labels->opacity[group]),&value,0,100)){selected.opacity[group]=std::clamp(value,0.f,100.f);changed=true;}}
  if(outfit.native){int shoes=selected.shoes;SectionInset(ui,32.f);if(ui->checkbox(ui->user,StringView(labels->shoes),&shoes)){selected.shoes=shoes!=0;changed=true;}}
  if(outfit.skinControl){int tone=selected.skinTone;SectionInset(ui,32.f);if(ui->checkbox(ui->user,StringView(labels->tone),&tone)){selected.skinTone=tone!=0;changed=true;}}
 };
 for(std::size_t category=0;category<2;++category){c.categoryExpanded[category]=Section(ui,c.categoryTitles[category],c.categoryExpanded[category]);if(!c.categoryExpanded[category])continue;
  for(const auto& look:catalog){const bool free=look.generalFree;if(free!=(category==1))continue;drawLook(look.key,look.hero,look.character,look.ownership,false);}
  if(category==0)drawLook("chiyo-crimson",104001,"",c.storeOwnership,true);
 }
 if(changed||apply){
  if(changed)++c.uiRevision;
  if(apply){++c.uiApplyRevision;c.activation=settings;}
  auto& edit=c.edits.Write();edit.requested=settings;edit.activated=c.activation;edit.revision=c.uiRevision;edit.applyRevision=c.uiApplyRevision;
  c.edits.Publish();
 }
 }catch(...){}
}
void PrepareUi(Context& c){
 auto titles=[](const std::string& label,const std::string& id){return std::array<std::string,2>{label+"  +###"+id,label+"  -###"+id};};
 c.categoryTitles={titles(c.text.Text("category.paid","Paid outfits"),"special-paid"),titles(c.text.Text("category.free.available","Free outfits"),"special-free")};
 c.globalTitles=titles(c.text.Text("global.title","Global settings"),"special-global");
 c.troubleshootingTitles=titles(c.text.Text("troubleshooting.title","Troubleshooting"),"special-troubleshooting");
 c.troubleshootingText=c.text.Text("troubleshooting.help","Apply exclusive dorm appearances to the original skin; use store appearances while wearing that appearance.\nThis plugin has paid and free sections. Ownership of the corresponding skin is required.\nIf models appear distorted or abnormal, disable the affected outfit and contact DC/@1yuz3._ in the Cabbird Discord server. Attach Cabbird\\logs\\cabbird-runtime.jsonl from the launcher directory and describe where and under what circumstances the issue occurred.");
 c.globalLabels={c.text.Text("action.apply","Apply / rebuild selected outfits"),c.text.Text("global.enabled","Enable special appearance and opacity"),c.text.Text("global.interfaces","Include character UI / PV models"),c.text.Text("global.inertia","Garment inertia and external motion")};
 const char* keys[]{"opacity.sleeves","opacity.coat","opacity.underwear","opacity.stockings","opacity.bra"};
 const char* labels[]{"Lace sleeves opacity","Outer outfit and decorations opacity","Underwear opacity","Stockings opacity","Bra opacity"};
 for(const auto& outfit:c.outfits){UiLabels ui;auto character=c.text.Text(outfit.characterKey,outfit.character),look=c.text.Text(outfit.outfitKey,outfit.outfit);std::string_view args[]{character,look};ui.section=titles(c.text.Format("outfit.section","{0} - {1}",args),"outfit-"+outfit.key);
  ui.enabled=c.text.Text("outfit.enabled","Apply this outfit")+"###enabled-"+outfit.key;
  ui.shoes=c.text.Text("option.shoes","Show native shoes")+"###shoes-"+outfit.key;
  ui.tone=c.text.Text("outfit.skin","Local skin tone override")+"###skin-"+outfit.key;
  for(int group:outfit.groups)ui.opacity[group]=(outfit.key=="chiyo"&&group==3?c.text.Text("opacity.pantyhose","Pantyhose opacity"):outfit.native&&group==2?c.text.Text("opacity.skirt","Skirt opacity"):outfit.key=="chiyo-crimson"?c.text.Text("opacity.kimono","Kimono opacity"):c.text.Text(keys[group],labels[group]))+"###opacity-"+outfit.key+"-"+std::to_string(group);
  ui.kimono=c.text.Text("option.kimono","Show kimono and back bows")+"###kimono-"+outfit.key;if(outfit.key=="chiyo-crimson"){ui.garmentVisible=c.text.Text("option.garment_visible","Show kimono body, sleeves and skirt")+"###garment-visible-"+outfit.key;ui.bowVisible=c.text.Text("option.bow_visible","Show bows and floral ornaments")+"###bow-visible-"+outfit.key;}
  c.labels.push_back(std::move(ui));
 }
 c.requested=c.settings;
}
CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw,const CabbirdIl2CppApiV2* api)noexcept{auto& c=*static_cast<Context*>(raw);try{native::Require(api,"Cleanup runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Shutdown(r);});cleanup.Step([&]{c.ownership.Clear(r);});cleanup.Finish();c.equippedDisplays.clear();return Ok();}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw)noexcept{auto& c=*static_cast<Context*>(raw);bool skins=false;for(const auto& [id,skin]:c.skins)skins|=skin->Count()!=0;if(!c.retarget.RequiresCleanup()&&!c.partitions.Count()&&!c.opacity.Count()&&!c.splitOpacity.Count()&&!skins&&!c.ownership.RequiresCleanup())return Ok();return c.il2cpp->with_runtime_v2(c.il2cpp->user,CleanupRuntime,&c);}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host,void** output)noexcept{if(!host||!output)return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);*output=nullptr;try{
 auto c=std::make_unique<Context>(host);c->core=Query<CabbirdCoreServiceV1>(host,CABBIRD_CORE_SERVICE_V1_ID);auto invocation=cabbird::sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID,2);c->il2cpp=invocation&&invocation.get()->struct_size>=sizeof(CabbirdIl2CppServiceV2)?invocation.get():nullptr;c->player=Query<CabbirdUnityPlayerServiceV1>(host,CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);c->windows=Query<CabbirdWindowServiceV1>(host,CABBIRD_WINDOW_SERVICE_V1_ID);c->lifecycle=Query<CabbirdGameLifecycleServiceV1>(host,CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);auto* hooks=Query<CabbirdUnityMethodHookServiceV1>(host,CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
 if(!c->core||!c->core->log||!c->core->plugin_directory||!c->il2cpp||!c->il2cpp->with_runtime_v2||!c->il2cpp->release_handles||!c->player||!c->player->snapshot||!c->windows||!c->windows->register_window||!c->windows->release_window||!c->windows->begin||!c->windows->end||!c->lifecycle||!c->lifecycle->register_stop_cleanup||!c->lifecycle->unregister_stop_cleanup||!hooks||!hooks->create||!hooks->refresh||!hooks->release||!hooks->begin_callback||!hooks->end_callback||!hooks->with_runtime)return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
 c->scheduler=Query<CabbirdSchedulerServiceV1>(host,CABBIRD_SCHEDULER_SERVICE_V1_ID);if(!c->scheduler||!c->scheduler->schedule)return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
 c->retarget.Bind(hooks,c->il2cpp);c->ownership.Bind(hooks);c->ownership.clothingId=[context=c.get()](special_dorm::Runtime& r){if(!context->storeClothingIdCache)context->storeClothingIdCache=special_dorm::StoreClothingId(r);return context->storeClothingIdCache;};auto* context=c.get();auto logger=[context](const std::string& line){Log(*context,CABBIRD_CORE_LOG_LEVEL_V1_INFO,"SpecialAppearanceandOpacity: "+line);};c->retarget.activeEntity=[context](special_dorm::Runtime& r){
  auto* mine=context->localPlayer.Get(r);if(mine){auto* mount=r.Ref(mine,"mountData");auto* rider=mount?Call(r,mount,"GetRiderEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle"):nullptr;
   for(auto* handle:std::array<Object*,2>{rider,Call(r,mine,"GetHeroEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle")}){auto* entity=handle?Call(r,handle,"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"):nullptr;auto* data=entity?r.Ref(entity,"data"):nullptr;if(data)return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));}
  }const auto player=ReadPlayer(context->player);return PlayerValid(player)?player.entity_id:std::uint64_t{0};
 };c->retarget.beforeRelease=[context](special_dorm::Runtime& r){ClearAppearance(*context,r);};c->retarget.log=logger;c->splitOpacity.log=logger;
 c->ownership.log=logger;c->partitions.log=logger;c->retarget.afterPose=[context](special_dorm::Runtime& r){for(auto& [id,skin]:context->skins)skin->Refresh(r);context->partitions.AfterPose(r);Snapshot(*context);};
 std::size_t size{};auto status=c->core->plugin_directory(c->core->user,nullptr,&size);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_BUFFER_TOO_SMALL)return status;std::string directory(size,'\0');status=c->core->plugin_directory(c->core->user,directory.data(),&size);if(!Succeeded(status))return status;while(!directory.empty()&&directory.back()=='\0')directory.pop_back();auto assets=std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()),directory.size()))/"assets";
 auto read=[&](const std::string& file){std::ifstream input(assets/file);native::Require(bool(input),"Outfit data unavailable: "+file);return Json::parse(input);};auto roster=read("outfits.json");std::set<std::string> keys;std::set<int> units;
 for(const auto& row:roster.at("outfits")){Outfit outfit{row.at("key"),row.at("characterKey"),row.at("character"),row.at("outfitKey"),row.at("outfit"),row.at("hero"),row.at("unit"),row.at("groups").get<std::vector<int>>(),row.value("native",false),row.value("allowSameUnit",false),row.value("skinControl",true),row.value("item",0),row.value("generalFree",false)};native::Require(keys.insert(outfit.key).second&&units.insert(outfit.unit).second,"Duplicate special outfit entry");for(int group:outfit.groups)native::Require(group>=0&&group<5,"Invalid outfit opacity group");
  if(row.contains("garment")){auto job=std::make_unique<ProfileJob>();job->unit=outfit.unit;job->garment=assets/row.at("garment").get<std::string>();job->partition=assets/row.at("partition").get<std::string>();job->skin=assets/row.at("skin").get<std::string>();c->profiles.emplace(outfit.unit,std::move(job));}
  c->opacity.rendererGroups[outfit.unit]=row.at("opacityGroups").get<std::map<std::string,int>>();auto ownership=c->ownership.Register({outfit.hero,outfit.unit,row.value("item",0),outfit.key=="chiyo-crimson",outfit.key});if(outfit.key=="chiyo-crimson")c->storeOwnership=ownership;c->outfits.push_back(std::move(outfit));
 }
 c->retarget.tailProfile=read("tail-motion.json");
 Json lookSchema={{"type","object"},{"properties",{{"enabled",{{"type","boolean"}}},{"skinTone",{{"type","boolean"}}},{"shoes",{{"type","boolean"}}},{"kimono",{{"type","boolean"}}},{"garmentVisible",{{"type","boolean"}}},{"bowVisible",{{"type","boolean"}}},{"opacity",{{"type","array"},{"minItems",4},{"maxItems",5},{"items",{{"type","number"},{"minimum",0},{"maximum",100}}}}}}}};
 status=c->config.Bind(host,"special-dorm-outfit-settings",ObjectSchema({{"enabled",{{"type","boolean"}}},{"interfaceModels",{{"type","boolean"}}},{"inertiaEnabled",{{"type","boolean"}}},{"looks",{{"type","object"},{"additionalProperties",lookSchema}}}}));if(!Succeeded(status))return status;try{if(auto saved=c->config.Read())c->settings=saved->get<Settings>();}catch(...){}
 c->migratedSettings=special_dorm::MigrateLookKeys(c->settings.looks);
 for(const auto& outfit:c->outfits){auto& look=c->settings.looks[outfit.key];for(int i=0;i<5;++i)look.opacity[i]=std::clamp(look.opacity[i],0.f,100.f);}
 PrepareUi(*c);
 status=c->lifecycle->register_stop_cleanup(c->lifecycle->user,Cleanup,c.get(),&c->cleanup);if(!Succeeded(status))return status;*output=c.release();return Ok();
 }catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw)noexcept{try{auto& c=*static_cast<Context*>(raw);CabbirdWindowSpecV1 spec{sizeof(spec)};auto title=c.text.Text("window.title","Special Appearance & Opacity");spec.id=cabbird::sdk::StringView("special-dorm-outfit");spec.title=cabbird::sdk::StringView(title);spec.initial_width=410;spec.initial_height=500;spec.minimum_width=200;spec.minimum_height=120;spec.maximum_width=8192;spec.maximum_height=8192;spec.default_open=1;if(c.migratedSettings&&!c.config.Queue(Json(c.settings)))return Status(CABBIRD_STATUS_V1_FAILED);auto status=c.windows->register_window(c.windows->user,&spec,&c.window);if(Succeeded(status)){c.migratedSettings=false;c.running.store(true);}return status;}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw,std::uint32_t)noexcept{try{auto& c=*static_cast<Context*>(raw);c.running.store(false);if(c.uiRevision!=c.processedRevision&&!c.config.Queue(Json(c.settings)))return Status(CABBIRD_STATUS_V1_FAILED);bool saved=c.config.Stop();if(c.retarget.RequiresCleanup()||c.ownership.RequiresCleanup()||!saved)return Status(CABBIRD_STATUS_V1_FAILED);if(c.cleanup.id){auto status=c.lifecycle->unregister_stop_cleanup(c.lifecycle->user,c.cleanup);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;c.cleanup={};}if(c.window.id){auto status=c.windows->release_window(c.windows->user,c.window);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;c.window={};}return Ok();}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
void CABBIRD_CALL Unload(void* raw)noexcept{try{delete static_cast<Context*>(raw);}catch(...){}}
}
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor)noexcept{if(!descriptor||descriptor->struct_size<sizeof(*descriptor)||descriptor->api_major!=CABBIRD_PLUGIN_API_V1_MAJOR)return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);*descriptor={sizeof(*descriptor),CABBIRD_PLUGIN_API_V1_MAJOR,CABBIRD_PLUGIN_API_V1_MINOR,cabbird::sdk::StringView("cabbird.special-dorm-outfit"),cabbird::sdk::StringView("Special Appearance & Opacity"),cabbird::sdk::StringView("Lazarites"),cabbird::sdk::StringView("1.2.2"),Load,Start,Stop,Unload,Update,Draw};return Ok();}
