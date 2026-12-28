#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/player_motion.h"
#include "cabbird/sdk/profile.hpp"
#include "map_runtime.hpp"
#include "saved_points.hpp"
#include "tracked_access.hpp"

#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace {
using namespace cabbird::plugins;
struct Settings {
    int relative{1}, setRotation{}, trackRoles{};
    // Whether the game is asked to take the player to another map when the
    // traced task stands in one.
    int crossMap{1};
    int snapGround{}, closeMap{1}, ctrlMapClick{};
    std::uint32_t mapKey{}, pointPage{};
    std::string pointFile{"teleport-points.json"};
    std::string pointFilter;
    std::array<double, 3> position{}, rotation{};
    std::uint32_t page{}, pageSize{8}, trackedKey{}, tracedKey{}, sideKey{};
    float width{600}, height{670};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, relative, setRotation, trackRoles, crossMap,
                                                snapGround, closeMap, ctrlMapClick, mapKey, pointFile, pointFilter, pointPage,
                                                position, rotation, page, pageSize, trackedKey, tracedKey, sideKey,
                                                width, height)
Json Schema() {
    auto schema = ObjectSchema({{"relative", ToggleSchema()},
                         {"setRotation", ToggleSchema()},
                         {"trackRoles", ToggleSchema()},
                         {"crossMap", ToggleSchema()},
                         {"snapGround", ToggleSchema()}, {"closeMap", ToggleSchema()}, {"ctrlMapClick", ToggleSchema()},
                         {"mapKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
                         {"pointFile", {{"type", "string"}, {"minLength", 1}, {"maxLength", 240}}},
                         {"pointFilter", {{"type", "string"}, {"maxLength", 160}}},
                         {"pointPage", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000}}},
                         {"position", ArraySchema(3, NumberSchema(-1e6, 1e6))},
                         {"rotation", ArraySchema(3, NumberSchema(-1e6, 1e6))},
                         {"page", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000}}},
                         {"pageSize", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}},
                         {"trackedKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
                         {"tracedKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
                         {"sideKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
                         {"width", NumberSchema(100, 8192)},
                         {"height", NumberSchema(100, 8192)}});
    // Existing version-2 documents predate the new optional settings.
    auto& required = schema["required"];
    for (const auto* key : {"snapGround", "closeMap", "ctrlMapClick", "mapKey", "pointFile", "pointFilter", "pointPage"})
        std::erase_if(required.get_ref<Json::array_t&>(), [&](const auto& value) { return value == key; });
    return schema;
}
bool Valid(const Settings& s) {
    return Toggle(s.relative) && Toggle(s.setRotation) && Toggle(s.trackRoles) &&
           Toggle(s.crossMap) && Toggle(s.snapGround) && Toggle(s.closeMap) && Toggle(s.ctrlMapClick) && s.mapKey <= 255 &&
           !s.pointFile.empty() && s.pointFile.size() <= 240 && s.pointFilter.size() <= 160 && s.pointPage <= 10000 &&
           InRange(s.position, -1e6, 1e6) && InRange(s.rotation, -1e6, 1e6) && s.page <= 1000000 &&
           s.pageSize >= 1 && s.pageSize <= 64 && Range(s.width, 100, 8192) && Range(s.height, 100, 8192) &&
           s.trackedKey <= 255 && s.tracedKey <= 255 && s.sideKey <= 255;
}
struct Intent {
    bool controlled{};
    bool ground{};
    std::int32_t pointScene{};
    EntityMove move;
};
struct Model {
    CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
    std::shared_ptr<const EntityFrame> roles;
    std::shared_ptr<const EntityIdentities> identities;
};
struct Vector3 {
    float x{}, y{}, z{};
};
struct TrackedTarget {
    enum class Status { NotRead, Tracking, Idle, Failed };
    Status status{Status::NotRead};
    std::array<double, 3> position{};
    std::int32_t id{}, node_type{}, world_map_id{}, scene_id{};
    std::uint64_t generation{};
    std::string name;
};
// A player-placed map marker. The game keeps these in MapStore.m_markInfoDic, not in
// curTargetInfo: tracing a marker only sets a per-map flag there and leaves the position zero.
struct MapMark {
    std::uint32_t map_id{}, mark_id{};
    std::array<double, 3> position{};
    std::string notes;
};
enum class PointFileOperation { Import, Export, OpenDirectory };
struct PointFileRequest {
    PointFileOperation operation{};
    std::string file;
    std::shared_ptr<const player_teleport::SavedPoints::List> points;
};
struct Context {
    const CabbirdInputServiceV1* clickInput{};
    bool leftWasDown{true};
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    const CabbirdUnityEntitiesServiceV1* entities{};
    const CabbirdUnityTransformServiceV1* transforms{};
    const CabbirdIl2CppServiceV2* mapIl2cpp{};
    const CabbirdUnityPlayerMotionServiceV1* motion{};
    const CabbirdStorageServiceV1* storage{};
    const CabbirdSchedulerServiceV1* scheduler{};
    player_teleport::SavedPoints savedPoints;
    player_teleport::MapRuntime mapRuntime; // Game domain only.
    std::string stateDirectory;
    std::array<char, 161> pointName{};
    std::array<char, 241> pointFile{};
    std::array<char, 161> pointFilter{};
    std::atomic<std::shared_ptr<const std::string>> savePointName, extraError;
    std::atomic<std::shared_ptr<const player_teleport::SavedPoint>> savedTeleport;
    std::atomic_bool mapTeleport{}, mapClose{true}, ctrlMapClick{}, fileBusy{};
    std::atomic_bool groundEnabled{}, crossMapEnabled{true};
    std::mutex fileMutex;
    std::optional<PointFileRequest> fileRequest;
    std::optional<EntityMove> groundMove;
    std::array<double, 3> groundReturn{};
    std::array<double, 3> groundHold{};
    bool groundKnownHeight{true};
    float groundSearchHeight{200};
    std::optional<std::int32_t> collisionMask;
    std::string groundProfileError;
    double groundRemaining{}, groundPoll{};
    bool cursorMove{};
    int cursorPollFrames{};
    std::mutex settingsMutex;
    Settings settings, effective;
    std::atomic_bool readPositionRequested{}, coordinateTeleportRequested{};
    std::atomic_bool tracking{}, rescan{}, busy{};
    std::atomic_bool readTracked{}, teleportTracked{}, hotkeyTeleport{};
    // Manual map markers: read on demand, then teleport by index (position captured on the UI thread).
    std::atomic_bool readMarks{};
    std::atomic_bool readTracedTarget{}, readSideTarget{};
    std::atomic_bool markTeleport{};
    std::atomic<float> markX{}, markY{}, markZ{};
    std::atomic<std::shared_ptr<const std::vector<MapMark>>> marks;
    // Map the player is in right now (MapService.m_Local.m_CacheMapId); markers of other maps are
    // listed but their distance is meaningless.
    std::atomic<std::uint32_t> currentMapId{};
    // Resolved targets: the main-line task is always traced, a side task only when chosen, so they
    // are read and teleported independently.
    std::atomic_bool tracedTargetValid{};
    std::atomic<std::int32_t> tracedTargetTask{};
    std::atomic<double> tracedTargetX{}, tracedTargetY{}, tracedTargetZ{};
    // The node of a task flickers: for a frame it can miss `hasTaskTracePos`, and a read would then
    // fall back to the node of another scene and name a place far away. The last place that belonged
    // to the player's own scene is kept briefly so such a frame does not move the target.
    struct LastPlace {
        std::int32_t task{};
        std::int32_t scene{};
        double x{}, y{}, z{};
        std::chrono::steady_clock::time_point at{};
    };
    LastPlace lastMainPlace{}, lastSidePlace{};
    std::atomic_bool teleportTracedTarget{}, hotkeyTracedTarget{}, pendingTracedTarget{};
    // The traced task stands in another map, so the game has to take the
    // player there instead of the player being moved inside the map.
    std::atomic_bool tracedTargetCrossMap{};
    std::atomic_bool transferTracedTarget{};
    // The question of the game is answered a moment after it was asked.
    std::atomic_bool confirmTransfer{};
    // The jump screen has to be confirmed once per transfer, or it is pressed again every tick.
    // The map page stalls while it opens, so the press waits until the page has been seen twice,
    // and is repeated once at most if the game never asks its question.
    std::int32_t jumpAttempts{};
    double jumpTimer{};
    std::int32_t pageSeen{};
    std::atomic_bool jumpAnswered{};
    // After a cross-map jump the map changes; the target is read and teleported again once it does.
    std::atomic_bool awaitingArrival{};
    std::atomic<std::uint32_t> mapBeforeTransfer{};
    double arrivalTimer{};
    double arrivalDeadline{};
    // Right after a scene change the player is not readable for a moment; the target read waits for it.
    std::atomic_bool awaitingRead{};
    // After the jump the game is still placing the player; a write in that window is ignored.
    std::atomic_bool settleArmed{};
    double settleTimer{};
    std::atomic_bool verifyArmed{};
    // Counts the reads of one click. The first read of the game can still answer with the step that
    // was just finished, so a click reads once more before anything is moved.
    int confirmReads{};
    // The last place the plugin moved the player to. A read that answers with it again is the step
    // that was just finished, so only that case is worth a second look before moving.
    std::array<double, 3> lastMoveTarget{};
    bool lastMoveValid{};
    // Where the player stood when the teleport was queued. The check asks whether the player moved
    // at all, not whether the landing point equals the target: a dungeon floor or a wall can leave a
    // few metres between the two, and repeating the write would only move the player again.
    std::array<double, 3> verifyFrom{};
    double verifyTimer{};
    std::array<double, 3> expected{};
    std::int32_t retries{};
    double readDeadline{};
    double confirmDelay{};
    double confirmWait_{};
    // The pages of the game are told once, so the search can be followed.
    std::atomic_bool pagesLogged{};
    // Display names, read from the task metadata the manager already loads.
    std::atomic<std::shared_ptr<const std::string>> tracedTargetName;
    std::atomic<std::shared_ptr<const std::string>> sideTargetName;
    std::atomic_bool sideTargetValid{};
    std::atomic<std::int32_t> sideTargetTask{};
    std::atomic<double> sideTargetX{}, sideTargetY{}, sideTargetZ{};
    std::atomic_bool teleportSideTarget{}, hotkeySideTarget{}, pendingSideTarget{};
    CabbirdGenerationHandleV1 motionHold{};
    double holdRemaining{};
    std::atomic<std::shared_ptr<const Intent>> intent;
    std::atomic<std::shared_ptr<const Model>> model;
    std::atomic<std::shared_ptr<const TrackedTarget>> tracked;
    std::shared_ptr<const EntityFrame> gameRoles;
    std::shared_ptr<const EntityIdentities> gameIdentities;
    EntityMover mover;
    std::optional<EntityMove> controlled;
    std::uint32_t baselineSequence{};
    std::uint32_t pollFailure{};
    std::uint64_t readGeneration{};
    double scanRemaining{}, scanStep{}, trackingElapsed{};
    std::uint64_t scene{};
    bool windowInitialized{}, worldActive{};
};
void LogFailure(Context& c, std::string_view message) {
    if (c.core && c.core->log)
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
}
void LogInfo(Context& c, std::string_view message) {
    if (c.core && c.core->log)
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
}
void PublishEffectiveLocked(Context& c) noexcept {
    c.tracking.store(c.effective.trackRoles != 0);
    c.groundEnabled.store(c.effective.snapGround != 0);
    c.mapClose.store(c.effective.closeMap != 0);
    c.ctrlMapClick.store(c.effective.ctrlMapClick != 0);
    c.crossMapEnabled.store(c.effective.crossMap != 0);
}
void SaveSettingsLocked(Context& c) {
    if (!c.config.Queue(Json(c.settings)))
        LogFailure(c,c.text.Text("error.save","Could not save player teleport settings"));
}
void SetToggle(Context& c, int Settings::* member, bool value, bool transient) {
    std::scoped_lock lock(c.settingsMutex);
    c.effective.*member = value ? 1 : 0;
    PublishEffectiveLocked(c);
    if (!transient && c.settings.*member != (value ? 1 : 0)) {
        c.settings.*member = value ? 1 : 0;
        SaveSettingsLocked(c);
    }
}
// Draw owns settingsMutex while editing its controls.
void DrawToggle(Context& c, const char* key, const char* english, int Settings::* member) {
    int value = c.settings.*member;
    if (c.ui->checkbox(c.ui->user,StringView(c.text.Text(key,english)),&value)) {
        c.settings.*member = c.effective.*member = value;
        PublishEffectiveLocked(c);
    }
}
Settings IntentSettingsLocked(Context& c) {
    auto value = c.settings;
    value.relative = c.effective.relative;
    value.setRotation = c.effective.setRotation;
    value.snapGround = c.effective.snapGround;
    return value;
}
void ExtraFailure(Context& c, std::string message) {
    LogFailure(c, message);
    c.extraError.store(std::make_shared<const std::string>(std::move(message)));
}
bool TrackedPositionReady(const TrackedTarget& target) noexcept {
    return target.status == TrackedTarget::Status::Tracking &&
           std::isfinite(target.position[0]) && std::isfinite(target.position[1]) &&
           std::isfinite(target.position[2]) &&
           (target.position[0] != 0.0 || target.position[1] != 0.0 || target.position[2] != 0.0);
}
void ReleaseMotionHold(Context& c) {
    if (!c.motion || c.motionHold.id == 0) {
        c.motionHold = {};
        c.holdRemaining = 0;
        return;
    }
    const auto status = c.motion->release(c.motion->user, c.motionHold);
    if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND &&
        status.code != CABBIRD_STATUS_V1_UNAVAILABLE)
        LogFailure(c, Format(c.text, "error.hold_release", "Could not release the movement hold (status {0})",
                             {std::to_string(status.code)}));
    c.motionHold = {};
    c.holdRemaining = 0;
}
bool BeginMotionHold(Context& c, const CabbirdUnityPlayerSnapshotV1& player) {
    if (!c.motion || !c.motion->acquire) {
        LogFailure(c, c.text.Text("error.hold_unavailable", "Player movement hold is unavailable"));
        return false;
    }
    ReleaseMotionHold(c);
    CabbirdUnityPlayerMotionRequestV1 request{sizeof(request)};
    request.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
    request.entity_id = player.entity_id;
    CabbirdGenerationHandleV1 handle{};
    const auto status = c.motion->acquire(c.motion->user, &request, &handle);
    if (!Succeeded(status)) {
        LogFailure(c, Format(c.text, "error.hold", "Could not hold the player in place (status {0})",
                             {std::to_string(status.code)}));
        return false;
    }
    c.motionHold = handle;
    c.holdRemaining = 5.0;
    return true;
}
void ReportMoveFailure(Context& c, MoveState state) {
    std::string message;
    switch (state) {
        case MoveState::Reverted:
            message = c.text.Text("result.reverted", "The game moved the entity away from the target");
            break;
        case MoveState::Unavailable:
            message = c.text.Text("result.unavailable", "Teleport service unavailable");
            break;
        case MoveState::Refused:
            message = c.text.Text("result.refused", "The game or host refused the teleport");
            break;
        case MoveState::Invalid:
            message = c.text.Text("result.invalid", "Coordinates must be finite and within +/-1e6");
            break;
        default:
            return;
    }
    LogFailure(c, message);
}
void Queue(Context& c, const Model& model, std::uint64_t entity, bool controlled) {
    if (!controlled && (!model.identities || !model.identities->contains(entity)))
        return;
    bool expected = false;
    if (!c.busy.compare_exchange_strong(expected, true))
        return;
    auto intent = std::make_shared<Intent>();
    const auto settings = IntentSettingsLocked(c);
    intent->controlled = controlled;
    intent->ground = controlled && settings.snapGround != 0;
    intent->move.entity = entity;
    intent->move.scene = model.player.generation;
    intent->move.player = model.player.entity_id;
    intent->move.kind = settings.relative ? MoveKind::Relative : MoveKind::Absolute;
    intent->move.position = settings.position;
    intent->move.setRotation = settings.setRotation != 0;
    intent->move.rotation = settings.rotation;
    if (!controlled)
        intent->move.identity = model.identities->at(entity);
    c.intent.store(std::move(intent));
}
void QueueToPosition(Context& c, const CabbirdUnityPlayerSnapshotV1& player,
                     const std::array<double, 3>& position) {
    bool expected = false;
    if (!c.busy.compare_exchange_strong(expected, true))
        return;
    auto intent = std::make_shared<Intent>();
    intent->controlled = true;
    intent->move.entity = player.entity_id;
    intent->move.scene = player.generation;
    intent->move.player = player.entity_id;
    intent->move.kind = MoveKind::Absolute;
    intent->move.position = position;
    intent->move.setRotation = false;
    c.intent.store(std::move(intent));
}
void StartTrackedTeleport(Context& c, const CabbirdUnityPlayerSnapshotV1& player, const TrackedTarget& target) {
    if (!TrackedPositionReady(target)) {
        LogFailure(c, c.text.Text("log.no_tracked_target", "No tracked target is available for teleport"));
        return;
    }
    if (!c.busy.load(std::memory_order_relaxed))
        BeginMotionHold(c, player);
    QueueToPosition(c, player, target.position);
    if (!c.busy.load(std::memory_order_relaxed))
        ReleaseMotionHold(c);
}
enum class MapOperation { Cursor, Ground, CurrentWorld, Close };
struct MapCall {
    Context& owner;
    MapOperation operation{};
    std::array<double, 3> position{};
    std::int32_t world{};
    bool found{}, mapClosed{};
    std::string error;
    bool knownHeight{true}, requireCollision{true}, immediate{true}, prepareHold{};
    float searchHeight{200};
    std::array<double, 3> hold{};
};
CabbirdStatusV1 CABBIRD_CALL MapCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& call = *static_cast<MapCall*>(raw);
    try {
        if (!player_teleport::MetadataApiAvailable(api)) {
            call.error = "Map reflection or value-layout metadata is unavailable";
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        const cabbird::sdk::il2cpp::Context runtime(api->v1);
        const player_teleport::Managed managed(runtime, *api);
        auto& map = call.owner.mapRuntime;
        if (call.operation == MapOperation::Cursor) {
            const auto p = map.Cursor(managed, call.searchHeight);
            if (!p) {
                call.mapClosed = true;
                call.error = call.owner.text.Text("error.open-map", "Open the world map first");
                return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            }
            call.position = {p->x, p->y, p->z};
        } else if (call.operation == MapOperation::Ground) {
            if (!call.owner.collisionMask) {
                call.error = call.owner.groundProfileError;
                return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            }
            player_teleport::Vec3 result{};
            const player_teleport::Vec3 target{static_cast<float>(call.position[0]), static_cast<float>(call.position[1]),
                static_cast<float>(call.position[2])};
            call.found = map.Ground(managed, target,
                {call.knownHeight, call.requireCollision, call.immediate, call.searchHeight, *call.owner.collisionMask}, result);
            if (call.found) call.position = {result.x, result.y, result.z};
            else if (call.prepareHold) {
                const auto hold = map.GroundHold(managed, target, call.knownHeight, call.searchHeight);
                call.hold = {hold.x, hold.y, hold.z};
            }
        } else if (call.operation == MapOperation::Close) {
            map.CloseMap(managed);
        } else call.world = map.CurrentWorld(managed);
        return cabbird::sdk::Ok();
    } catch (const std::exception& error) {
        try { call.error = error.what(); } catch (...) {}
    } catch (...) { try { call.error = "Map metadata call failed"; } catch (...) {} }
    return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
}
bool CallMap(MapCall& call) {
    auto& c = call.owner;
    if (!c.mapIl2cpp || !c.mapIl2cpp->with_runtime_v2) {
        call.error = "Map metadata service is unavailable";
        return false;
    }
    const auto status = c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, MapCallback, &call);
    if (!Succeeded(status) && call.error.empty()) call.error = "Map metadata call is unavailable";
    return Succeeded(status);
}
void PollControlled(Context& c, const CabbirdUnityPlayerSnapshotV1& player) {
    if (!c.controlled)
        return;
    if (!PlayerValid(player) || player.generation != c.controlled->scene ||
        player.entity_id != c.controlled->entity) {
        ReleaseMotionHold(c);
        c.controlled.reset();
        c.groundMove.reset();
        c.cursorMove = false;
        c.busy.store(false);
        return;
    }
    CabbirdUnityPlayerWriteResultV1 result{sizeof(result)};
    const auto status = c.teleport->state(c.teleport->user, &result);
    if (!Succeeded(status)) {
        if (status.code != CABBIRD_STATUS_V1_UNAVAILABLE && status.code != CABBIRD_STATUS_V1_NOT_FOUND &&
            status.code != CABBIRD_STATUS_V1_CANCELLED && status.code != c.pollFailure)
            LogFailure(c, Format(c.text, "error.verification", "Player teleport verification failed (status {0})",
                                 {std::to_string(status.code)}));
        c.pollFailure = status.code;
        return;
    }
    c.pollFailure = 0;
    if (result.request_sequence == c.baselineSequence)
        return;
    if (result.entity_id != c.controlled->entity)
        return;
    if (result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_PENDING)
        return;
    if (result.result_code != CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) {
        LogFailure(c, Format(c.text, "error.result",
                             "Player teleport failed (result {0}, request {1}, offset {2} m)",
                             {std::to_string(result.result_code), std::to_string(result.request_sequence),
                              Number(result.position_error)}));
        ReleaseMotionHold(c);
        c.groundMove.reset();
    } else if (c.motionHold.id != 0 && !c.groundMove) {
        if (c.cursorMove) ReleaseMotionHold(c);
        else c.holdRemaining = std::min(c.holdRemaining, 0.5);
    }
    if (!c.groundMove) c.cursorMove = false;
    c.controlled.reset();
    c.busy.store(c.groundMove.has_value());
}
void ApplyControlled(Context& c, const EntityMove& move, const CabbirdUnityPlayerSnapshotV1& player) {
    if (!c.teleport) {
        ReportMoveFailure(c, MoveState::Unavailable);
        c.busy.store(false);
        return;
    }
    if (!PlayerValid(player) || move.entity != player.entity_id || move.scene != player.generation) {

        c.busy.store(false);
        return;
    }
    auto target = move.position;
    if (move.kind == MoveKind::Relative)
        for (std::size_t axis = 0; axis < 3; ++axis) target[axis] += player.position[axis];
    if (!ValidVector(target.data()) || (move.setRotation && !ValidVector(move.rotation.data()))) {
        ReportMoveFailure(c, MoveState::Invalid);
        c.busy.store(false);
        return;
    }
    CabbirdUnityPlayerWriteResultV1 previous{sizeof(previous)};
    c.baselineSequence =
        Succeeded(c.teleport->state(c.teleport->user, &previous)) ? previous.request_sequence : 0;
    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
    request.entity_id = move.entity;
    request.flags = move.setRotation ? CABBIRD_UNITY_PLAYER_WRITE_V1_SET_ROTATION : 0;
    std::copy(target.begin(), target.end(), request.position);
    std::copy(move.rotation.begin(), move.rotation.end(), request.euler_degrees);
    const auto status = c.teleport->teleport(c.teleport->user, &request);
    if (!Succeeded(status)) {
        LogFailure(c, Format(c.text, "error.request", "Player teleport request failed (status {0})",
                             {std::to_string(status.code)}));
        c.busy.store(false);
        return;
    }
    c.controlled = move;
    c.pollFailure = 0;
}

void StartExtraMove(Context& c, EntityMove move, const CabbirdUnityPlayerSnapshotV1& player,
                    bool ground, std::optional<float> cursorSearch = std::nullopt) {
    bool known_height = !cursorSearch;
    const float search_height = cursorSearch.value_or(200.f);
    if (move.kind == MoveKind::Relative)
        for (std::size_t i = 0; i < 3; ++i) move.position[i] += player.position[i];
    move.kind = MoveKind::Absolute;
    if (!ValidVector(move.position.data())) {
        ExtraFailure(c, c.text.Text("result.invalid", "Coordinates must be finite and within +/-1e6"));
        c.busy.store(false);
        return;
    }
    c.extraError.store({});
    if (ground) {
        if (std::abs(move.position[1]) > 5000) {
            known_height = false;
            move.position[1] = player.position[1];
        }
        MapCall sample{c, MapOperation::Ground, move.position};
        sample.knownHeight = known_height;
        sample.searchHeight = search_height;
        sample.prepareHold = true;
        if (!CallMap(sample)) {
            ExtraFailure(c, sample.error);
            c.busy.store(false);
            return;
        }
        const bool held = BeginMotionHold(c, player);
        if (!sample.found && !held) {
            ExtraFailure(c, c.text.Text("error.hold_unavailable", "Player movement hold is unavailable"));
            c.busy.store(false);
            return;
        }
        if (sample.found) move.position = sample.position;
        else {
            // Kibo keeps the destination loaded for up to 3.5 s before sampling again.
            c.groundMove = move;
            c.groundKnownHeight = known_height;
            c.groundSearchHeight = search_height;
            c.groundHold = sample.hold;
            std::copy(player.position, player.position + 3, c.groundReturn.begin());
            c.groundRemaining = 3.5;
            c.groundPoll = 0;
            c.cursorPollFrames = 0;
            move.position = c.groundHold;
        }
    }
    ApplyControlled(c, move, player);
    if (!c.controlled) {
        c.groundMove.reset();
        ReleaseMotionHold(c);
    } else if (cursorSearch) {
        c.cursorMove = true;
        if (c.mapClose.load()) {
            MapCall close{c, MapOperation::Close};
            if (!CallMap(close)) LogFailure(c, close.error);
        }
    }
}

void UpdateExtras(Context& c, const CabbirdUnityPlayerSnapshotV1& player, double delta, bool ctrlClick) {
    const bool live = PlayerValid(player);
    if (const auto name = c.savePointName.exchange({})) {
        if (live) {
            MapCall world{c, MapOperation::CurrentWorld};
            if (CallMap(world)) {
                try {
                    c.savedPoints.Merge({{*name, {player.position[0], player.position[1], player.position[2]}, world.world}});
                    c.extraError.store({});
                } catch (const std::exception& e) { ExtraFailure(c, e.what()); }
            } else ExtraFailure(c, world.error);
        } else ExtraFailure(c, c.text.Text("error.no_player", "A controlled player is required"));
    }
    if (c.groundMove) {
        c.groundRemaining -= std::max(0.0, delta);
        c.groundPoll -= std::max(0.0, delta);
        if (c.cursorMove) {
            ++c.cursorPollFrames;
            if (c.cursorPollFrames >= 3 || c.groundRemaining <= 0) c.groundPoll = 0;
        }
        if (!live || player.generation != c.groundMove->scene || player.entity_id != c.groundMove->entity) {
            c.groundMove.reset();
            c.cursorMove = false;
            ReleaseMotionHold(c);
            c.busy.store(c.controlled.has_value());
        } else if (!c.controlled && c.groundPoll <= 0) {
            c.groundPoll = .1;
            c.cursorPollFrames = 0;
            MapCall sample{c, MapOperation::Ground, c.groundMove->position};
            sample.knownHeight = c.groundKnownHeight;
            sample.searchHeight = c.groundSearchHeight;
            sample.immediate = false;
            sample.requireCollision = c.groundRemaining > 0;
            if (!sample.requireCollision && !sample.knownHeight) sample.position[1] = c.groundHold[1];
            const bool resolved = CallMap(sample);
            if (sample.found || !resolved || c.groundRemaining <= 0) {
                auto move = *c.groundMove;
                c.groundMove.reset();
                if (resolved && sample.found) move.position = sample.position;
                else {
                    move.position = c.groundReturn;
                    ExtraFailure(c, resolved ? c.text.Text("error.ground", "Ground was not loaded at the destination")
                                             : sample.error);
                }
                ApplyControlled(c, move, player);
                if (!c.controlled) {
                    c.cursorMove = false;
                    ReleaseMotionHold(c);
                }
            }
        }
    }
    if (const auto saved = c.savedTeleport.exchange({})) {
        if (live && !c.busy.load() && c.teleport) {
            MapCall world{c, MapOperation::CurrentWorld};
            if (saved->scene != 0 && (!CallMap(world) || world.world != saved->scene)) {
                ExtraFailure(c, c.text.Text("error.point-map", "This point belongs to another map"));
            } else {
                c.busy.store(true);
                EntityMove move;
                move.entity = player.entity_id;
                move.player = player.entity_id;
                move.scene = player.generation;
                move.kind = MoveKind::Absolute;
                move.position = saved->position;
                StartExtraMove(c, move, player, c.groundEnabled.load());
            }
        }
    }
    const bool requested = c.mapTeleport.exchange(false);
    if ((requested || ctrlClick) && live && !c.busy.load() && c.teleport) {
        MapCall cursor{c, MapOperation::Cursor};
        if (CallMap(cursor)) {
            c.busy.store(true);
            EntityMove move;
            move.entity = player.entity_id;
            move.player = player.entity_id;
            move.scene = player.generation;
            move.kind = MoveKind::Absolute;
            move.position = cursor.position;
            move.position[1] = player.position[1];
            StartExtraMove(c, move, player, true, cursor.searchHeight);
        } else if (requested || !cursor.mapClosed) ExtraFailure(c, cursor.error);
    }
}

void CABBIRD_CALL PointFileTask(void* raw, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::optional<PointFileRequest> request;
        { std::scoped_lock lock(c.fileMutex); request = std::exchange(c.fileRequest, {}); }
        if (request) {
            if (request->operation == PointFileOperation::OpenDirectory) {
                const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                    c.stateDirectory.data(), static_cast<int>(c.stateDirectory.size()), nullptr, 0);
                if (!size) throw std::runtime_error("Point directory is unavailable");
                std::wstring path(size, L'\0');
                MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, c.stateDirectory.data(),
                    static_cast<int>(c.stateDirectory.size()), path.data(), size);
                if (reinterpret_cast<std::intptr_t>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr,
                                                                SW_SHOWNORMAL)) <= 32)
                    throw std::runtime_error("Could not open the point directory");
            } else if (request->operation == PointFileOperation::Export) {
                const auto document = Json{{"name", "Cabbird"}, {"points", *request->points}}.dump(2);
                if (!Succeeded(c.storage->write_atomic(c.storage->user, StringView(request->file),
                    {reinterpret_cast<const std::uint8_t*>(document.data()), document.size()})))
                    throw std::runtime_error("Could not export the relative point file");
            } else {
                std::size_t size{};
                const auto query = c.storage->read(c.storage->user, StringView(request->file), {nullptr, 0}, &size);
                if (!Succeeded(query)) throw std::runtime_error("Could not open the relative point file");
                if (size == 0 || size > 4 * 1024 * 1024) throw std::runtime_error("Point file must contain 1 byte to 4 MiB");
                std::string text(size, '\0');
                if (!Succeeded(c.storage->read(c.storage->user, StringView(request->file),
                    {reinterpret_cast<std::uint8_t*>(text.data()), text.size()}, &size)) || size > text.size())
                    throw std::runtime_error("Could not read the complete point file");
                text.resize(size);
                auto name = request->file.substr(request->file.find_last_of("/\\") + 1);
                if (const auto dot = name.rfind('.'); dot != std::string::npos) name.resize(dot);
                c.savedPoints.Merge(player_teleport::ParsePoints(std::move(text), name));
            }
            c.extraError.store({});
        }
    } catch (const std::exception& e) { try { ExtraFailure(c, e.what()); } catch (...) {} }
      catch (...) { try { ExtraFailure(c, "Point file operation failed"); } catch (...) {} }
    c.fileBusy.store(false);
}
void QueuePointFile(Context& c, PointFileOperation operation) {
    bool expected = false;
    if (!c.scheduler || !c.scheduler->schedule || !c.storage ||
        !c.fileBusy.compare_exchange_strong(expected, true)) return;
    {
        std::scoped_lock lock(c.fileMutex);
        c.fileRequest = PointFileRequest{operation, c.settings.pointFile, c.savedPoints.Snapshot()};
    }
    CabbirdGenerationHandleV1 task{};
    if (!Succeeded(c.scheduler->schedule(c.scheduler->user, 0, PointFileTask, &c, &task))) {
        c.fileBusy.store(false);
        ExtraFailure(c, c.text.Text("error.file-task", "Could not schedule the point file operation"));
    }
}

CabbirdStatusV1 BindFeatureHotkeys(Context& c, const CabbirdHostApiV1* host) {
    const auto toggle = [&c](const char* id,const char* key,const char* english,int Settings::* member) {
        return FeatureHotkeys::Entry{id,key,english,
            [&c,member]{ std::scoped_lock lock(c.settingsMutex); return c.settings.*member != 0; },
            [&c,member](bool value,bool transient){ SetToggle(c,member,value,transient); },{}};
    };
    const auto action = [](const char* id,const char* key,const char* english,std::function<void()> run,
                           std::uint32_t legacyKey = 0) {
        FeatureHotkeys::Binding binding{legacyKey,0,FeatureHotkeys::Mode::Press};
        if (!FeatureHotkeys::ValidBinding(binding,false)) binding = {};
        return FeatureHotkeys::Entry{id,key,english,{},{},std::move(run),binding};
    };
    return c.hotkeys.Bind(host,c.text,{
        toggle("relative","settings.relative","Relative to the current world pivot",&Settings::relative),
        toggle("rotation","settings.set_rotation","Also set world rotation",&Settings::setRotation),
        toggle("track-roles","settings.track_roles","Track roles every 5 seconds",&Settings::trackRoles),
        toggle("cross-map","settings.cross_map","Let the game take the player to another map",&Settings::crossMap),
        toggle("snap-ground","settings.snap-ground","Snap to ground",&Settings::snapGround),
        toggle("close-map","settings.close-map","Close map after teleport",&Settings::closeMap),
        action("read-position","action.use_current","Use current world position",[&c]{c.readPositionRequested.store(true);}),
        action("teleport","action.teleport","Teleport controlled player",[&c]{c.coordinateTeleportRequested.store(true);}),
        action("refresh-roles","roles.rescan","Refresh role list",[&c]{c.rescan.store(true);}),
        action("read-tracked","tracked.read","Read tracked target position",[&c]{c.readTracked.store(true);}),
        action("tracked","hotkeys.action-tracked","Read and teleport to tracked target",[&c]{c.hotkeyTeleport.store(true);},c.settings.trackedKey),
        action("read-main","tracked.read_main_task","Read main task",[&c]{c.readTracedTarget.store(true);}),
        action("main-task","hotkeys.action-main","Read and teleport to main task",[&c]{c.hotkeyTracedTarget.store(true);},c.settings.tracedKey),
        action("read-side","tracked.read_side_task","Read side task",[&c]{c.readSideTarget.store(true);}),
        action("side-task","hotkeys.action-side","Read and teleport to side task",[&c]{c.hotkeySideTarget.store(true);},c.settings.sideKey),
        action("read-marks","tracked.read_marks","Read map markers",[&c]{c.readMarks.store(true);}),
        action("map-cursor","action.map-cursor","Teleport to map cursor",[&c]{c.mapTeleport.store(true);},c.settings.mapKey),
        action("save-point","points.save","Save current position",[&c]{
            std::scoped_lock lock(c.settingsMutex);
            c.savePointName.store(std::make_shared<const std::string>(c.pointName.data()));
        }),
        action("import-points","points.import","Import points",[&c]{
            std::scoped_lock lock(c.settingsMutex); QueuePointFile(c,PointFileOperation::Import);
        }),
        action("export-points","points.export","Export points",[&c]{
            std::scoped_lock lock(c.settingsMutex); QueuePointFile(c,PointFileOperation::Export);
        }),
        action("point-directory","points.directory","Open point directory",[&c]{
            std::scoped_lock lock(c.settingsMutex); QueuePointFile(c,PointFileOperation::OpenDirectory);
        })
    });
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const bool restored = c.hotkeys.ReleaseHolds();
        ReleaseMotionHold(c);
        return restored ? cabbird::sdk::Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void ClearTaskTarget(Context& c, bool side, bool clearTask = true) noexcept {
    if (side) {
        c.sideTargetValid.store(false);
        c.sideTargetName.store({});
        if (clearTask) c.sideTargetTask.store(0);
    } else {
        c.tracedTargetValid.store(false);
        c.tracedTargetName.store({});
        if (clearTask) c.tracedTargetTask.store(0);
    }
}

class TrackedReader final {
   public:
    TrackedReader(Context& context, const CabbirdIl2CppApiV2* api) : context_(context), api_(&api->v1), access_(*api) {}

    void Run(std::uint64_t generation) {
        CabbirdIl2CppImageV1* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr)
            return Fail(generation, "image");
        auto* entryClass = api_->il2cpp_class_from_name(image, "Azur.Gameplay", "AzurEntry");
        auto* storeManagerClass = api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "StoreManager");
        auto* mapStoreClass = api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "MapStore");
        auto* nodeInfoClass = api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "NodeTargetInfo");
        if (entryClass == nullptr || storeManagerClass == nullptr || mapStoreClass == nullptr ||
            nodeInfoClass == nullptr)
            return Fail(generation, "class lookup");

        CabbirdIl2CppObjectV1* entry = nullptr;
        if (!GetStatic(entryClass, "instance", &entry) || entry == nullptr)
            return Fail(generation, "AzurEntry.instance");
        CabbirdIl2CppObjectV1* storeManager = nullptr;
        if (!GetObject(entry, entryClass, "m_StoreManager", &storeManager) || storeManager == nullptr)
            return Fail(generation, "StoreManager");
        CabbirdIl2CppObjectV1* dictionary = nullptr;
        if (!GetObject(storeManager, storeManagerClass, "m_typeDict", &dictionary) || dictionary == nullptr)
            return Fail(generation, "m_typeDict");
        CabbirdIl2CppObjectV1* mapStore = FindMapStore(dictionary);
        if (mapStore == nullptr)
            return Fail(generation, "MapStore");
        CabbirdIl2CppObjectV1* current = nullptr;
        if (!GetObject(mapStore, mapStoreClass, "curTargetInfo", &current) || current == nullptr)
            return Fail(generation, "curTargetInfo");

        std::uint8_t tracing = 0;
        if (!GetScalar(current, nodeInfoClass, "isTracing", &tracing))
            return Fail(generation, "isTracing");
        auto target = std::make_shared<TrackedTarget>();
        target->generation = generation;
        if (tracing == 0) {
            target->status = TrackedTarget::Status::Idle;
            context_.tracked.store(std::move(target));
            return;
        }

        Vector3 position{};
        if (!GetScalar(current, nodeInfoClass, "pos", &position))
            return Fail(generation, "pos");
        if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z) ||
            (position.x == 0.0f && position.y == 0.0f && position.z == 0.0f)) {
            target->status = TrackedTarget::Status::Idle;
            context_.tracked.store(std::move(target));
            return;
        }
        target->status = TrackedTarget::Status::Tracking;
        target->position = {position.x, position.y, position.z};
        GetScalar(current, nodeInfoClass, "id", &target->id);
        GetScalar(current, nodeInfoClass, "nodeType", &target->node_type);
        GetScalar(current, nodeInfoClass, "worldMapId", &target->world_map_id);
        GetScalar(current, nodeInfoClass, "sceneId", &target->scene_id);
        target->name = ReadString(current, nodeInfoClass, "name");
        LogInfo(context_, "tracked target: pos=" + VectorText(target->position) + " name=" + target->name);
        context_.tracked.store(std::move(target));
    }

    // Reads MapStore.m_markInfoDic: mapId -> (markId -> MapPointItem). The ids are the dictionary
    // keys (the same-named item fields are empty), and the world position is the integer triple.
    void ReadMarks(std::uint64_t) {
        auto list = std::make_shared<std::vector<MapMark>>();
        auto* image = FindImage("Assembly-CSharp.dll");
        auto* entryClass = image ? api_->il2cpp_class_from_name(image, "Azur.Gameplay", "AzurEntry") : nullptr;
        auto* storeClass = image ? api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "StoreManager") : nullptr;
        auto* mapStoreClass = image ? api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "MapStore") : nullptr;
        auto* itemClass = image ? api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "MapPointItem") : nullptr;
        if (entryClass == nullptr || storeClass == nullptr || mapStoreClass == nullptr || itemClass == nullptr) {
            LogFailure(context_, "manual marks read failed: class lookup");
            context_.marks.store(std::move(list));
            return;
        }
        CabbirdIl2CppObjectV1* entry = nullptr;
        CabbirdIl2CppObjectV1* storeManager = nullptr;
        CabbirdIl2CppObjectV1* dictionary = nullptr;
        if (!GetStatic(entryClass, "instance", &entry) || entry == nullptr ||
            !GetObject(entry, entryClass, "m_StoreManager", &storeManager) || storeManager == nullptr ||
            !GetObject(storeManager, storeClass, "m_typeDict", &dictionary) || dictionary == nullptr) {
            LogFailure(context_, "manual marks read failed: store lookup");
            context_.marks.store(std::move(list));
            return;
        }
        auto* mapStore = FindMapStore(dictionary);
        CabbirdIl2CppObjectV1* marks = nullptr;
        if (mapStore == nullptr ||
            !GetObject(mapStore, mapStoreClass, "m_markInfoDic", &marks) || marks == nullptr) {
            LogFailure(context_, "manual marks read failed: m_markInfoDic");
            context_.marks.store(std::move(list));
            return;
        }
        for (const auto& outer : access_.Entries(marks)) {
            if (!outer.key || !outer.value) continue;
            const auto mapId = access_.Value<std::uint32_t>(outer.key);
            for (const auto& inner : access_.Entries(outer.value)) {
                if (!inner.key || !inner.value || list->size() >= 256) continue;
                auto* item = inner.value;
                if (!api_->il2cpp_class_is_assignable_from(itemClass, api_->il2cpp_object_get_class(item))) continue;
                MapMark mark;
                mark.map_id = mapId;
                mark.mark_id = access_.Value<std::uint32_t>(inner.key);
                std::int32_t x{}, y{}, z{};
                if (!GetScalar(item,itemClass,"posX",&x) || !GetScalar(item,itemClass,"posY",&y) ||
                    !GetScalar(item,itemClass,"posZ",&z)) continue;
                if (x == 0 && y == 0 && z == 0) continue;
                mark.position = {static_cast<double>(x),static_cast<double>(y),static_cast<double>(z)};
                mark.notes = ReadString(item,itemClass,"notes");
                list->push_back(std::move(mark));
            }
        }
        ReadCurrentMap();
        LogInfo(context_, "manual marks: " + std::to_string(list->size()));
        context_.marks.store(std::move(list));
    }

    // Resolves the traced task's target: the trace info names a world map object, and the map
    // manager turns that id into a position. Field reads plus one read-only game query.
    // Resolves one traced task target: the main-line task is always traced, a side task only when
    // the player picked it, so each is read and stored on its own.
    // The map the player is in right now.
    //
    // The current map id lives behind AzurWorld's static service:
    // SceneService.map (MapService) -> m_Local (LocalMap) -> m_CacheMapId.
    std::int32_t ReadCurrentMap() {
        context_.currentMapId.store(0);
        auto* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr) return 0;
        auto* worldClass = api_->il2cpp_class_from_name(image, "Lens.Gameplay.Modules.Azur", "AzurWorld");
        if (worldClass == nullptr) return 0;
        CabbirdIl2CppObjectV1 *sceneService{}, *mapService{}, *localMap{};
        std::int32_t mapId{};
        GetStatic(worldClass,"<service>k__BackingField",&sceneService);
        if (sceneService) GetObject(sceneService,api_->il2cpp_object_get_class(sceneService),"map",&mapService);
        if (mapService) GetObject(mapService,api_->il2cpp_object_get_class(mapService),"m_Local",&localMap);
        if (localMap) GetScalar(localMap,api_->il2cpp_object_get_class(localMap),"m_CacheMapId",&mapId);
        if (mapId <= 0) {
            const player_teleport::Managed managed(access_.runtime,access_.extended);
            mapId = context_.mapRuntime.CurrentWorld(managed);
        }
        if (mapId > 0) context_.currentMapId.store(static_cast<std::uint32_t>(mapId));
        return mapId;
    }

    // The place of the traced task, from the node of the map that stands for it.
    //
    // The map keeps a node for every task, and the node of the task that is
    // followed knows where the task wants the player to go to. The node asks
    // the game to refresh that place first, so the place the plugin reads is
    // the place the player sees on the map.
    bool ReadTracedNode(Vector3& position, std::int32_t& sceneId, std::string& name,
                        std::int32_t scene = 0) {
        auto* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr) return false;
        // The manager of the map.
        auto* worldClass = api_->il2cpp_class_from_name(image, "Lens.Gameplay.Modules.Azur", "AzurWorld");
        if (worldClass == nullptr) return false;
        const auto* getMapMgr = access_.MethodNamed(worldClass, "get_MapMgr", 0);
        if (getMapMgr == nullptr) return false;
        CabbirdIl2CppObjectV1* exception = nullptr;
        CabbirdIl2CppObjectV1* manager =
            access_.Invoke(getMapMgr, nullptr, nullptr, &exception);
        if (manager == nullptr || exception != nullptr) return false;
        auto* managerClass = api_->il2cpp_object_get_class(manager);
        const auto* getDic = access_.MethodNamed(managerClass, "GetMapNodeDic", 2);
        if (getDic == nullptr) return false;
        // The scene the player stands in first: inside a task scene the world maps only hold the
        // place of the open world, while the scene itself holds the node of the followed task.
        for (const std::int32_t mapId : {scene, 100, 101, 200}) {
            if (mapId <= 0) continue;
            auto id = mapId;
            std::uint8_t all = 1;
            void* arguments[]{&id, &all};
            CabbirdIl2CppObjectV1* dictionary = nullptr;
            exception = nullptr;
            dictionary = access_.Invoke(getDic, manager, arguments, &exception);
            if (dictionary == nullptr) continue;
            // The dictionary and every node list are snapshotted by their public methods.
            for (const auto& entry : access_.Entries(dictionary)) {
                for (auto* node : access_.Items(entry.value)) {
                    if (!node) continue;
                    auto* nodeClass = api_->il2cpp_object_get_class(node);
                    std::uint8_t has{};
                    if (!GetScalar(node,nodeClass,"hasTaskTracePos",&has) || !has) continue;
                    if (const auto* refresh = access_.MethodNamed(nodeClass,"RefreshNodeTraceState",0)) {
                        exception = nullptr;
                        access_.Invoke(refresh,node,nullptr,&exception);
                        if (exception) continue;
                    }
                    Vector3 found{};
                    if (!GetScalar(node,nodeClass,"taskTracePos",&found) ||
                        !std::isfinite(found.x) || !std::isfinite(found.y) || !std::isfinite(found.z) ||
                        (found.x == 0 && found.y == 0 && found.z == 0)) continue;
                    position = found;
                    GetScalar(node,nodeClass,"taskTraceSceneId",&sceneId);
                    name = ReadString(node,nodeClass,"name");
                    return true;
                }
            }
        }
        return false;
    }

    // The class with the given name, in any of the images of the game.
    //
    // The game is built from many images, and a class is not always in the
    // one the plugin starts with.
    CabbirdIl2CppClassV1* FindClassAnyImage(const char* namespaze, const char* name) {
        return access_.FindClass(namespaze,name);
    }

    // The plays of the game, by the name of their class.
    //
    // The game keeps every one of its managers in one dictionary, and the
    // name of the class tells them apart.
    CabbirdIl2CppObjectV1* FindPlay(const char* className) {
        auto* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr) return nullptr;
        auto* playClass = api_->il2cpp_class_from_name(image, "Azur.Gameplay.Core.Play", "AzurPlay");
        if (playClass == nullptr) return nullptr;
        CabbirdIl2CppObjectV1* plays = nullptr;
        GetStatic(playClass,"m_AzurPlaysDict",&plays);
        if (plays == nullptr) return nullptr;
        for (const auto& entry : access_.Entries(plays))
            if (entry.value && ClassName(entry.value) == className) return entry.value;
        return nullptr;
    }

    // The jump types of the game, by the name of their class.
    //
    // The manager of the jumps holds one of them for every kind of jump.
    CabbirdIl2CppObjectV1* FindJumpType(const char* className) {
        auto* manager = FindPlay("Azur.Gameplay.Jump.JumpManager");
        if (manager == nullptr) return nullptr;
        auto* managerClass = api_->il2cpp_object_get_class(manager);
        CabbirdIl2CppObjectV1* dictionary = nullptr;
        if (!GetObject(manager, managerClass, "m_jumpDict", &dictionary) || dictionary == nullptr)
            return nullptr;
        for (const auto& entry : access_.Entries(dictionary))
            if (entry.value && ClassName(entry.value) == className) return entry.value;
        return nullptr;
    }

    // Whether the task stands in the map the player is in.
    //
    // The game answers the question itself, so the answer is the same as the
    // one the button of the task gives.
    bool TaskInCurrentScene(std::int32_t task) {
        auto* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr) return true;
        auto* pageTask = api_->il2cpp_class_from_name(image, "Azur.Gameplay.UI", "PageTask");
        if (pageTask == nullptr) return true;
        const auto* method = access_.MethodNamed(pageTask,
                                                                      "IsTaskTargetInCurrentScene", 1);
        if (method == nullptr) return true;
        auto value = task;
        void* arguments[]{&value};
        CabbirdIl2CppObjectV1* exception = nullptr;
        auto* boxed = access_.Invoke(method, nullptr, arguments, &exception);
        if (boxed == nullptr || exception != nullptr) return true;
        return access_.Value<bool>(boxed);
    }

    // Ask the game to take the player to the traced task in another map.
    //
    // The button of the task opens the place of the task, and the game asks
    // the player before it sends the request to the server. The plugin asks
    // for the same thing and answers the question of the game by itself, so
    // the player is taken there without the question and without the wait.
    bool RequestCrossMapTransfer(std::int32_t task) {
        auto* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr) return false;
        auto* pageTask = FindClassAnyImage("Azur.Gameplay.UI", "PageTask");
        if (pageTask == nullptr) {
            LogFailure(context_, "cross map: the page of the task is missing");
            return false;
        }
        const auto* open = access_.MethodNamed(pageTask, "OpenTaskJumpTarget", 3);
        if (open == nullptr) {
            LogFailure(context_, "cross map: the entry of the task is missing");
            return false;
        }
        auto id = task;
        std::uint8_t guide = 0;
        void* arguments[]{&id, nullptr, &guide};
        CabbirdIl2CppObjectV1* exception = nullptr;
        access_.Invoke(open, nullptr, arguments, &exception);
        if (exception != nullptr) {
            LogFailure(context_, "cross map: the game refused to open the task");
            return false;
        }
        LogInfo(context_, "cross map: the place of the task " + std::to_string(task) +
                           " was opened");
        return true;
    }

    // The question the game asks, and the button that answers it.
    //
    // The game asks the player before it sends the request to the server. The
    // question is a page of the game, and its button of confirmation is
    // pressed here, so the player is taken there without a question.
    bool ConfirmTransferPrompt() {
        auto* image = FindImage("Assembly-CSharp.dll");
        if (image == nullptr) return false;
        // The manager of the pages.
        auto* managerClass = FindClassAnyImage("Azur.Gameplay.UI", "UIManager");
        if (managerClass == nullptr) return false;
        const auto* getAll = access_.MethodNamed(managerClass, "GetAllPages", 1);
        if (getAll == nullptr) {
            LogFailure(context_, "cross map: the pages of the game cannot be read");
            return false;
        }
        CabbirdIl2CppObjectV1* candidate = nullptr;
        const CabbirdMethodInfoV1* candidateConfirm = nullptr;
        std::string candidateName;
        bool pressedThisPoll{};

        // The game keeps its pages in two groups.
        for (std::int32_t group = 0; group < 2; ++group) {
            auto value = group;
            void* arguments[]{&value};
            CabbirdIl2CppObjectV1* exception = nullptr;
            auto* list = access_.Invoke(getAll, nullptr, arguments, &exception);
            if (list == nullptr) continue;
            for (auto* page : access_.Items(list)) {
                if (page == nullptr) continue;
                const auto name = ClassName(page);
                auto* pageClass = api_->il2cpp_object_get_class(page);
                // The jump screen of the big map has to be confirmed by pressing its own entry, the
                // same call its button makes; the question that follows is answered below.
                if (!context_.jumpAnswered.load() && !pressedThisPoll && context_.jumpAttempts < 4 &&
                    name.find("BigMap") != std::string::npos) {
                    // The page is counted once per poll: pressing while it is still opening is what
                    // gets swallowed, so the first press waits for a second sighting. The scan for
                    // the question continues in this same poll.
                    ++context_.pageSeen;
                    if (context_.pageSeen >= 2 && context_.jumpTimer <= 0.0) {
                        if (const auto* jump = access_.MethodNamed(
                                pageClass, "TeleportAndTraceNodeLogic", 0)) {
                            CabbirdIl2CppObjectV1* jumpException = nullptr;
                            access_.Invoke(jump, page, nullptr, &jumpException);
                            pressedThisPoll = true;
                            ++context_.jumpAttempts;
                            context_.jumpTimer = 1.0;
                            LogInfo(context_, "cross map: the entry of the big map was pressed (attempt " +
                                std::to_string(context_.jumpAttempts) + ")" +
                                (jumpException != nullptr ? " (failed)" : ""));
                        }
                    }
                }
                // The button of confirmation of the question.
                const auto* confirm = access_.MethodNamed(pageClass, "OnClick_Confirm", 0);
                if (confirm == nullptr) continue;
                // The question of the game is a tip of the game, and not
                // another window of the game.
                if (name.find("Tip") != std::string::npos) {
                    if (!AnswerQuestion(page, confirm))
                        return false;
                    context_.jumpAnswered.store(true);
                    LogInfo(context_, "cross map: the question of the game was answered, the tip is " + name);
                    return true;
                }
                if (candidate == nullptr) {
                    candidate = page;
                    candidateName = name;
                    candidateConfirm = confirm;
                }
            }
        }

        // The question of the game is not always a tip, and when there is no
        // tip the only window that can be answered is taken.
        if (candidate != nullptr) {
            if (!AnswerQuestion(candidate, candidateConfirm))
                return false;
            LogInfo(context_, "cross map: the question of the game was answered, the window is " +
                                  candidateName);
            return true;
        }
        return false;
    }

    // The button of confirmation of a window of the game is pressed.
    bool AnswerQuestion(CabbirdIl2CppObjectV1* page, const CabbirdMethodInfoV1* confirm) {
        CabbirdIl2CppObjectV1* error = nullptr;
        access_.Invoke(confirm, page, nullptr, &error);
        if (error != nullptr) {
            LogFailure(context_, "cross map: the question of the game could not be answered");
            return false;
        }
        return true;
    }

    void ReadTracedTarget(std::uint64_t, bool side) {
        auto* image = FindImage("Assembly-CSharp.dll");
        auto* entryClass = image ? api_->il2cpp_class_from_name(image, "Azur.Gameplay", "AzurEntry") : nullptr;
        auto* storeClass = image ? api_->il2cpp_class_from_name(image, "Lens.Gameplay.UI", "StoreManager") : nullptr;
        CabbirdIl2CppObjectV1* entry = nullptr;
        CabbirdIl2CppObjectV1* storeManager = nullptr;
        CabbirdIl2CppObjectV1* dictionary = nullptr;
        if (entryClass == nullptr || storeClass == nullptr || !GetStatic(entryClass, "instance", &entry) ||
            entry == nullptr || !GetObject(entry, entryClass, "m_StoreManager", &storeManager) ||
            storeManager == nullptr || !GetObject(storeManager, storeClass, "m_typeDict", &dictionary) ||
            dictionary == nullptr) {
            LogFailure(context_, "traced target read failed: store lookup");
            return;
        }
        auto* taskManager = FindPlay("Azur.Gameplay.Task.TaskManager");
        std::int32_t storeTask{};
        if (auto* store = FindStore(dictionary, "Lens.Gameplay.UI.TaskStore")) {
            auto* storeKlass = api_->il2cpp_object_get_class(store);
            GetScalar(store, storeKlass, "<highestPriorityTraceTask>k__BackingField", &storeTask);
        }
        // The task manager lists every traced task, main line first, side tasks after it.
        std::vector<std::int32_t> apiList;
        if (taskManager) {
            const auto* getList = access_.MethodNamed(api_->il2cpp_object_get_class(taskManager),"GetTraceTaskList",0);
            if (getList) {
                auto* list = access_.Call(getList,taskManager);
                for (auto* boxed : access_.Items(list,16)) {
                    const auto id = access_.Value<std::int32_t>(boxed);
                    if (id > 0) apiList.push_back(id);
                }
            }
        }
        std::vector<std::int32_t> candidates;
        if (side) {
            // Newest first, and the always-traced main task is not a side task.
            for (auto it = apiList.rbegin(); it != apiList.rend(); ++it)
                if (*it != storeTask) candidates.push_back(*it);
        } else {
            if (storeTask > 0) candidates.push_back(storeTask);
            for (const auto id : apiList)
                if (std::find(candidates.begin(), candidates.end(), id) == candidates.end())
                    candidates.push_back(id);
        }
        auto* taskManagerClass = taskManager != nullptr ? api_->il2cpp_object_get_class(taskManager) : nullptr;
        CabbirdIl2CppObjectV1* infos = nullptr;
        if (taskManagerClass) GetStatic(taskManagerClass,"taskTraceInfos",&infos);
        auto* worldClass = api_->il2cpp_class_from_name(image, "Lens.Gameplay.Modules.Azur", "AzurWorld");
        auto* mapClass = api_->il2cpp_class_from_name(image, "Azur.Gameplay.World", "WorldMapMgr");
        CabbirdIl2CppObjectV1* mapManager = nullptr;
        if (worldClass != nullptr) {
            if (const auto* get = access_.MethodNamed(worldClass, "get_WorldMapMgr", 0)) {
                CabbirdIl2CppObjectV1* exception = nullptr;
                mapManager = access_.Invoke(get, nullptr, nullptr, &exception);
                if (exception != nullptr) mapManager = nullptr;
            }
        }
        // The manager already loads the task metadata for the HUD, and that carries the name.
        const auto task_name = [&](std::int32_t task) {
            if (!taskManager || task <= 0) return std::string{};
            const auto* method = access_.MethodNamed(api_->il2cpp_object_get_class(taskManager),"TryGetLoadedTaskMetadata",1);
            if (!method) return std::string{};
            void* args[]{&task};
            auto* metadata = access_.Call(method,taskManager,args);
            return metadata ? ReadString(metadata,api_->il2cpp_object_get_class(metadata),"<mainTaskName>k__BackingField") : std::string{};
        };
        // The node of the followed task knows where the task stands, and unlike the trace info it is
        // there inside task scenes as well - the game only creates the trace info outside them.
        const auto here = ReadCurrentMap();
        struct NodePlace {
            bool found{};
            Vector3 position{};
            std::int32_t scene{};
            std::string name;
        };
        // Nodes are read for the scenes that matter and remembered for this read only: the scene of
        // the player and the scene of the task at hand, both known at run time. Only when a task
        // names no scene are the world maps of the game tried, so a map added later needs no edit.
        std::map<std::int32_t, NodePlace> nodes;
        const auto nodeFor = [&](std::int32_t scene) -> const NodePlace& {
            const auto found = nodes.find(scene);
            if (found != nodes.end()) return found->second;
            NodePlace place{};
            if (scene > 0) {
                place.found = ReadTracedNode(place.position, place.scene, place.name, scene);
                // The node of a task can miss its trace flag for the frame a read lands on. Asking
                // once more costs one dictionary walk and keeps the click on a real place.
                if (!place.found) {
                    NodePlace again{};
                    if (ReadTracedNode(again.position, again.scene, again.name, scene)) place = again;
                }
            }
            return nodes.emplace(scene, place).first->second;
        };
        // The world maps of the game are only a fallback for a task that names no scene. When the
        // player stands somewhere else, a node of those maps names a place in a scene the player is
        // not in, so nothing is reported instead of something wrong.
        const bool worldLayer = here == 100 || here == 101 || here == 200;
        const auto anyWorldNode = [&]() -> const NodePlace& {
            static const NodePlace none{};
            if (here > 0 && !worldLayer) return none;
            for (const std::int32_t scene : {100, 101, 200}) {
                const auto& place = nodeFor(scene);
                if (place.found) return place;
            }
            return none;
        };
        const auto traceEntries = access_.Entries(infos);
        std::string tried;
        for (const auto task : candidates) {
            CabbirdIl2CppObjectV1* traceInfo = nullptr;
            for (const auto& traceEntry : traceEntries) {
                if (!traceEntry.key || !traceEntry.value || access_.Value<std::int32_t>(traceEntry.key) != task) continue;
                const auto values = access_.Items(traceEntry.value,1);
                if (!values.empty()) traceInfo = values.front();
                break;
            }
            // A candidate without a trace info is still worth reading: the node of the task may name
            // the place even when the game created no trace info for it.
            std::int32_t worldMapId{};
            // The HUD context of the trace info carries the scene and the map of the objective. The
            // scene is the only scene reading that works inside a task scene, where the map service
            // reports none.
            std::int32_t hudScene{};
            if (auto* hud = access_.BoxField(traceInfo,"m_HudContext")) {
                auto* cls = api_->il2cpp_object_get_class(hud);
                GetScalar(hud,cls,"m_SceneId",&hudScene);
                GetScalar(hud,cls,"m_WorldMapId",&worldMapId);
            }
            // The trigger data of the trace info names the objective itself: the scene it stands in
            // and its position. Inside a task scene this is the only source the game fills in - the
            // world map id stays 0 there.
            Vector3 triggerPos{};
            Vector3 triggerPosValue{};
            std::int32_t triggerScene{};
            std::int64_t triggerTarget{};
            bool haveTrigger{};
            if (traceInfo != nullptr) {
                if (auto* klass = api_->il2cpp_object_get_class(traceInfo)) {
                    CabbirdIl2CppObjectV1* trigger = nullptr;
                    if (GetObject(traceInfo,klass,"<TriggerData>k__BackingField",&trigger)) {
                        if (trigger != nullptr) {
                            auto* triggerClass = api_->il2cpp_object_get_class(trigger);
                            GetScalar(trigger, triggerClass, "<sceneId>k__BackingField", &triggerScene);
                            GetScalar(trigger, triggerClass, "<targetId>k__BackingField", &triggerTarget);
                            CabbirdIl2CppObjectV1* position = nullptr;
                            GetObject(trigger,triggerClass,"<targetPos>k__BackingField",&position);
                            if (position != nullptr) {
                                auto* positionClass = api_->il2cpp_object_get_class(position);
                                haveTrigger = GetScalar(position, positionClass, "<x>k__BackingField", &triggerPosValue.x) &&
                                    GetScalar(position, positionClass, "<y>k__BackingField", &triggerPosValue.y) &&
                                    GetScalar(position, positionClass, "<z>k__BackingField", &triggerPosValue.z) &&
                                    std::isfinite(triggerPosValue.x) &&
                                    std::isfinite(triggerPosValue.y) && std::isfinite(triggerPosValue.z) &&
                                    !(triggerPosValue.x == 0.0f && triggerPosValue.y == 0.0f &&
                                      triggerPosValue.z == 0.0f);
                            }
                        }
                    }
                }
            }
            Vector3 found{};
            bool resolved{};
            // The node of a map is only about the world maps: inside a task scene or a dungeon the
            // map manager still answers for map 100 and would place the task on the open world. The
            // task's own trace info is the source that follows the player into those scenes.
            // The map table holds the place of every object of a map, loaded or not, so it answers
            // for objectives that stand in a scene this one cannot place locally.
            const auto byTable = [&]() {
                if (worldMapId == 0) return false;
                auto* tableClass = api_->il2cpp_class_from_name(image, "Azur.Gameplay.Table", "TDWorldmapTable");
                if (tableClass == nullptr) return false;
                const auto* getData = access_.MethodNamed(tableClass, "GetData", 2);
                if (getData == nullptr) return false;
                auto id = worldMapId;
                auto scene = hudScene != 0 ? hudScene : here;
                void* arguments[]{&id, &scene};
                CabbirdIl2CppObjectV1* exception = nullptr;
                auto* row = access_.Invoke(getData, nullptr, arguments, &exception);
                if (row == nullptr || exception != nullptr) return false;
                auto* rowClass = api_->il2cpp_object_get_class(row);
                const auto* getPosition = access_.MethodNamed(rowClass, "get_Position", 0);
                if (getPosition == nullptr) return false;
                exception = nullptr;
                auto* boxed = access_.Invoke(getPosition, row, nullptr, &exception);
                if (boxed == nullptr || exception != nullptr) return false;
                if (access_.Name(boxed) != "UnityEngine.Vector3") return false;
                found = access_.Value<Vector3>(boxed);
                if (!std::isfinite(found.x) || !std::isfinite(found.y) || !std::isfinite(found.z)) return false;
                // A row without a place answers with zeros, and an id of another layer answers with a
                // number no place of this game has. The world coordinates sit within a few thousand.
                const auto plausible = [](double v) { return std::abs(v) <= 5000.0; };
                if (!plausible(found.x) || !plausible(found.y) || !plausible(found.z) ||
                    (found.y == 0.0f && found.z == 0.0f)) {
                    LogInfo(context_, "traced target: the map table has no usable place for " +
                                       std::to_string(worldMapId) + " (" + Number(found.x) + ',' +
                                       Number(found.y) + ',' + Number(found.z) + ")");
                    return false;
                }
                LogInfo(context_, "traced target: the map table gave the place of the task");
                return true;
            };
            const auto byMap = [&]() {
                if (worldMapId == 0 || mapManager == nullptr || mapClass == nullptr) return false;
                const auto* resolve =
                    access_.MethodNamed(mapClass, "GetWorldMapCreatePos", 2);
                if (resolve == nullptr) return false;
                auto id = worldMapId;
                void* arguments[]{&id, &found};
                CabbirdIl2CppObjectV1* exception = nullptr;
                auto* boxed = access_.Invoke(resolve, mapManager, arguments, &exception);
                if (boxed == nullptr || exception != nullptr) {
                    LogInfo(context_, "traced target: the map call failed for " + std::to_string(worldMapId) +
                                       (exception != nullptr ? " (exception)" : " (no result)"));
                    return false;
                }
                if (!access_.Value<bool>(boxed)) {
                    LogInfo(context_, "traced target: the map knows no place for " + std::to_string(worldMapId));
                    return false;
                }
                LogInfo(context_, "traced target: the map gave the place of the task");
                return true;
            };
            const bool triggerInScene = haveTrigger && (triggerScene == 0 || here <= 0 || triggerScene == here);
            // The node of the player's own scene is the exact place of a task standing there; the node
            // of the task's scene is the only source for a task of another scene. Everything else is
            // asked from the map, which knows exact places within the scene it belongs to.
            const auto& inSceneNode = nodeFor(here);
            const auto& taskNode = hudScene != 0 ? nodeFor(hudScene) : inSceneNode;
            std::int32_t chosenScene{};
            const auto useNode = [&](const NodePlace& place) {
                found = place.position;
                resolved = true;
                chosenScene = place.scene;
                worldMapId = 0;
                LogInfo(context_, "traced target: the node of the task gave the place, scene " +
                                   std::to_string(place.scene));
            };
            // A task that stands in the player's own scene is read from the map first: the map entry
            // is static and cannot flicker, while the node of a task can miss its flag for a frame.
            // The node is the source for a task of another scene, where the map only knows the
            // entrance of that scene.
            const bool inSceneTask = hudScene == 0 || hudScene == here;
            const auto takeMap = [&]() {
                if (!(byMap() || byTable())) return false;
                resolved = true;
                chosenScene = hudScene != 0 ? hudScene : here;
                return true;
            };
            if (triggerInScene) {
                found = triggerPosValue;
                resolved = true;
                chosenScene = triggerScene != 0 ? triggerScene : here;
                worldMapId = 0;
                LogInfo(context_, "traced target: the trigger of the task gave the place, scene " +
                                   std::to_string(triggerScene));
            } else if (inSceneTask) {
                // The node of the task holds the place the game marks for the objective, which is the
                // exact point; the map entry is the place the object is created at and can sit a few
                // metres off it, so it is only the fallback.
                if (inSceneNode.found && inSceneNode.scene == here) useNode(inSceneNode);
                else if (!takeMap()) {
                    if (taskNode.found) useNode(taskNode);
                    else if (const auto& world = anyWorldNode(); world.found) useNode(world);
                }
            } else if (taskNode.found) {
                useNode(taskNode);
                LogInfo(context_, "traced target: the task stands in another scene");
            } else if (inSceneNode.found && inSceneNode.scene == here) {
                useNode(inSceneNode);
            } else if (!takeMap()) {
                if (const auto& world = anyWorldNode(); world.found) useNode(world);
            }            if (!resolved) {
                tried += " " + std::to_string(task) + ":no-pos(" + std::to_string(worldMapId) + ")";
                continue;
            }
            // A node can miss its trace flag for a single frame, and the fallback would then name a
            // place of another scene. The last place of this scene is kept for a moment instead.
            {
                auto& last = side ? context_.lastSidePlace : context_.lastMainPlace;
                const auto now = std::chrono::steady_clock::now();
                const bool inPlayerScene = here > 0 && chosenScene == here;
                if (inPlayerScene) {
                    last = {task, chosenScene, found.x, found.y, found.z, now};
                } else if (last.task == task && last.scene == here &&
                           now - last.at < std::chrono::seconds(3)) {
                    found = {static_cast<float>(last.x), static_cast<float>(last.y),
                             static_cast<float>(last.z)};
                    chosenScene = last.scene;
                    worldMapId = 0;
                    LogInfo(context_, "traced target: kept the last place of this scene, the node was "
                                       "not readable this time");
                }
            }
            auto label = task_name(task);
            if (label.empty()) {
                const auto& place = taskNode.found ? taskNode : inSceneNode;
                if (!place.name.empty()) label = place.name;
            }
            const auto name = std::make_shared<const std::string>(label);
            if (side)
                context_.sideTargetName.store(name);
            else
                context_.tracedTargetName.store(name);
            // The task stands in another map, so the player has to be taken
            // there by the game instead of being moved inside the map.
            if (!side) {
                // The node of the task knows the map it stands in, and that
                // is the same kind of number as the map the player is in.
                // An unreadable current map is not a different map: inside task scenes the game
                // reports none, and treating that as "elsewhere" would block the local teleport.
                context_.tracedTargetCrossMap.store(chosenScene != 0 && here > 0 && chosenScene != here);
                LogInfo(context_, "traced target: the task is in the map " + std::to_string(chosenScene) +
                                   ", the player is in the map " + std::to_string(here));
            }
            if (side) {
                context_.sideTargetX.store(found.x);
                context_.sideTargetY.store(found.y);
                context_.sideTargetZ.store(found.z);
                context_.sideTargetTask.store(task);
                context_.sideTargetValid.store(true);
            } else {
                context_.tracedTargetX.store(found.x);
                context_.tracedTargetY.store(found.y);
                context_.tracedTargetZ.store(found.z);
                context_.tracedTargetTask.store(task);
                context_.tracedTargetValid.store(true);
            }
            LogInfo(context_, std::string(side ? "side target: task=" : "traced target: task=") +
                std::to_string(task) + " worldMap=" + std::to_string(worldMapId) + " pos=(" + Number(found.x) +
                ',' + Number(found.y) + ',' + Number(found.z) + ")");
            return;
        }
        LogFailure(context_, std::string(side ? "side target: none" : "traced target: none") +
            (tried.empty() ? std::string() : " (" + tried.substr(1) + ")"));
    }
   private:
    void Fail(std::uint64_t generation, std::string_view stage) {
        auto target = std::make_shared<TrackedTarget>();
        target->status = TrackedTarget::Status::Failed;
        target->generation = generation;
        context_.tracked.store(std::move(target));
        LogFailure(context_, std::string("tracked target read failed: ") + std::string(stage));
    }

    CabbirdIl2CppImageV1* FindImage(const char* name) {
        auto* domain = api_->il2cpp_domain_get();
        if (domain == nullptr)
            return nullptr;
        std::size_t count = 0;
        const CabbirdIl2CppAssemblyV1** assemblies = api_->il2cpp_domain_get_assemblies(domain, &count);
        if (assemblies == nullptr)
            return nullptr;
        for (std::size_t index = 0; index < count; ++index) {
            auto* image = api_->il2cpp_assembly_get_image(assemblies[index]);
            if (image == nullptr)
                continue;
            const char* imageName = api_->il2cpp_image_get_name(image);
            if (imageName != nullptr && std::strcmp(imageName, name) == 0)
                return image;
        }
        return nullptr;
    }

    bool GetStatic(CabbirdIl2CppClassV1* cls, const char* field, CabbirdIl2CppObjectV1** out) {
        return access_.Static(cls, field, out);
    }

    bool GetObject(CabbirdIl2CppObjectV1* object, CabbirdIl2CppClassV1* cls, const char* field,
                   CabbirdIl2CppObjectV1** out) {
        return access_.Reference(object, cls, field, out);
    }

    template <typename T>
    bool GetScalar(CabbirdIl2CppObjectV1* object, CabbirdIl2CppClassV1* cls, const char* field, T* out) {
        return access_.Scalar(object, cls, field, out);
    }

    CabbirdIl2CppObjectV1* FindStore(CabbirdIl2CppObjectV1* dictionary, const char* className) {
        for (const auto& entry : access_.Entries(dictionary))
            if (entry.value && ClassName(entry.value) == className) return entry.value;
        return nullptr;
    }
    CabbirdIl2CppObjectV1* FindMapStore(CabbirdIl2CppObjectV1* dictionary) {
        return FindStore(dictionary, "Lens.Gameplay.UI.MapStore");
    }

    std::string ClassName(CabbirdIl2CppObjectV1* object) {
        return access_.Name(object);
    }

    std::string ReadString(CabbirdIl2CppObjectV1* object, CabbirdIl2CppClassV1* cls, const char* field) {
        CabbirdIl2CppObjectV1* value{};
        if (!GetObject(object,cls,field,&value) || access_.Name(value) != "System.String") return {};
        return access_.runtime.ReadString(value,4096).value_or(std::string{});
    }

    static std::string VectorText(const std::array<double, 3>& value) {
        char text[96]{};
        std::snprintf(text, sizeof(text), "(%.2f, %.2f, %.2f)", value[0], value[1], value[2]);
        return text;
    }

    Context& context_;
    const CabbirdIl2CppApiV1* api_{};
    player_teleport::TrackedAccess access_;
};
CabbirdStatusV1 TrackedUnavailable(Context& c, const char* reason) noexcept {
    try { LogFailure(c,std::string("Tracked target metadata: ") + reason); } catch (...) {}
    return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
}
CabbirdStatusV1 CABBIRD_CALL ReadTrackedCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).Run(c.readGeneration);
    } catch (const std::exception& e) {
        c.tracked.store({});
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        c.tracked.store({});
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL ReadTracedTargetCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    ClearTaskTarget(c,false);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).ReadTracedTarget(c.readGeneration, false);
    } catch (const std::exception& e) {
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL TransferTracedTargetCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).RequestCrossMapTransfer(c.tracedTargetTask.load());
    } catch (const std::exception& e) {
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL PollMapCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).ReadCurrentMap();
    } catch (const std::exception& e) {
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL ConfirmTransferCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).ConfirmTransferPrompt();
    } catch (const std::exception& e) {
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL ReadSideTargetCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    ClearTaskTarget(c,true);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).ReadTracedTarget(c.readGeneration, true);
    } catch (const std::exception& e) {
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL ReadMarksCallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (api == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        TrackedReader(c, api).ReadMarks(c.readGeneration);
    } catch (const std::exception& e) {
        c.marks.store({});
        return TrackedUnavailable(c,e.what());
    } catch (...) {
        c.marks.store({});
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    return cabbird::sdk::Ok();
}
void CABBIRD_CALL Update(void* raw, double delta) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (c.motionHold.id != 0) {
            c.holdRemaining -= std::max(0.0, delta);
            if (c.holdRemaining <= 0)
                ReleaseMotionHold(c);
        }
        const auto player = ReadPlayer(c.player);
        const bool live = PlayerValid(player);
        if (c.scene != player.generation || !live) {
            c.gameRoles.reset();
            c.gameIdentities.reset();
            c.scanRemaining = 0;
            c.scene = player.generation;
            c.tracked.store(std::shared_ptr<const TrackedTarget>{});
            c.readTracked.store(false);
            c.teleportTracked.store(false);
            c.hotkeyTeleport.store(false);
            // A pending cross-map transfer still owns its task id; visible
            // coordinates belong to the old player generation and cannot be used.
            ClearTaskTarget(c,false,false);
            ClearTaskTarget(c,true,false);
            ReleaseMotionHold(c);
        }
        {
            std::scoped_lock lock(c.settingsMutex);
            c.effective = c.settings;
            PublishEffectiveLocked(c);
        }
        c.hotkeys.Update();
        bool ctrlClick = false;
        CabbirdInputSnapshotV1 mouse{sizeof(mouse)};
        if (c.ctrlMapClick.load() && live && c.teleport && c.mapIl2cpp && !c.busy.load() &&
            c.clickInput && c.clickInput->snapshot && Succeeded(c.clickInput->snapshot(c.clickInput->user, &mouse))) {
            const bool down = (mouse.mouse_buttons & 1u) != 0;
            if (down && !c.leftWasDown && mouse.modifiers == CABBIRD_INPUT_MODIFIER_V1_CONTROL &&
                !mouse.capture_flags)
                ctrlClick = true;
            c.leftWasDown = down;
        } else c.leftWasDown = true;
        if (c.readPositionRequested.exchange(false)) {
            if (live) {
                std::scoped_lock lock(c.settingsMutex);
                c.settings.relative = c.effective.relative = 0;
                std::copy(player.position,player.position+3,c.settings.position.begin());
                SaveSettingsLocked(c);
            } else LogFailure(c,c.text.Text("error.no_player","A controlled player is required"));
        }
        if (c.coordinateTeleportRequested.exchange(false)) {
            if (live && c.teleport && !c.busy.load()) {
                Model current;
                current.player = player;
                std::scoped_lock lock(c.settingsMutex);
                Queue(c,current,player.entity_id,true);
            } else if (!live) LogFailure(c,c.text.Text("error.no_player","A controlled player is required"));
        }
        if (live && (!c.worldActive || !c.gameRoles))
            c.rescan.store(true);
        c.worldActive = live;
        PollControlled(c, player);
        UpdateExtras(c, player, delta, ctrlClick);
        const bool hotkeyRead = c.hotkeyTeleport.exchange(false);
        const bool buttonRead = c.readTracked.exchange(false);
        const bool can_read =
            live && c.mapIl2cpp && c.mapIl2cpp->with_runtime_v2;
        if (c.awaitingRead.load()) {
            c.readDeadline -= std::max(0.0, delta);
            if (can_read) {
                c.awaitingRead.store(false);
                c.settleArmed.store(true);
                c.settleTimer = 2.0;
                c.retries = 0;
                LogInfo(c, "arrival: the player is readable, waiting for the game to settle");
            } else if (c.readDeadline <= 0.0) {
                c.awaitingRead.store(false);
                LogFailure(c, c.text.Text("error.tracked_unavailable", "Tracked target reading is unavailable"));
            }
        }
        if (buttonRead || hotkeyRead) {
            if (can_read) {
                c.tracked.store(std::shared_ptr<const TrackedTarget>{});
                c.readGeneration = player.generation;
                const auto status = c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, ReadTrackedCallback, &c);
                const auto target = c.tracked.load();
                if (!Succeeded(status) && (!target || target->generation != player.generation)) {
                    auto failed = std::make_shared<TrackedTarget>();
                    failed->status = TrackedTarget::Status::Failed;
                    failed->generation = player.generation;
                    c.tracked.store(std::move(failed));
                }
                if (hotkeyRead) {
                    const auto fresh = c.tracked.load();
                    if (fresh && TrackedPositionReady(*fresh) && c.teleport &&
                        fresh->generation == player.generation)
                        StartTrackedTeleport(c, player, *fresh);
                    else
                        LogFailure(c, c.text.Text("log.no_tracked_target",
                                                  "No tracked target is available for teleport"));
                }
            } else if (hotkeyRead) {
                LogFailure(c, c.text.Text("error.tracked_unavailable",
                                          "Tracked target reading is unavailable"));
            }
        }
        if (c.settleArmed.load()) {
            c.settleTimer -= std::max(0.0, delta);
            if (c.settleTimer <= 0.0) {
                c.settleArmed.store(false);
                c.pendingTracedTarget.store(true);
                c.readTracedTarget.store(true);
                LogInfo(c, "arrival: reading the target after the wait");
            }
        }
        if (c.verifyArmed.load()) {
            c.verifyTimer -= std::max(0.0, delta);
            if (c.verifyTimer <= 0.0) {
                c.verifyArmed.store(false);
                const auto placed = ReadPlayer(c.player);
                if (PlayerValid(placed)) {
                    const auto dx = placed.position[0] - c.expected[0];
                    const auto dy = placed.position[1] - c.expected[1];
                    const auto dz = placed.position[2] - c.expected[2];
                    const auto distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                    const auto mx = placed.position[0] - c.verifyFrom[0];
                    const auto my = placed.position[1] - c.verifyFrom[1];
                    const auto mz = placed.position[2] - c.verifyFrom[2];
                    const auto moved = std::sqrt(mx * mx + my * my + mz * mz);
                    // A write that did not take leaves the player where it stood; a write that landed
                    // somewhere a few metres off is still the teleport the player asked for.
                    if (moved < 2.0 && c.retries < 2) {
                        ++c.retries;
                        LogInfo(c, "arrival: the teleport did not take (the player did not move), retrying");
                        // Put the player on the place that was asked for. Reading the target again
                        // would follow the task to its next step and keep moving the player on.
                        if (!c.busy.load(std::memory_order_relaxed)) BeginMotionHold(c, placed);
                        QueueToPosition(c, placed, c.expected);
                        if (!c.busy.load(std::memory_order_relaxed)) ReleaseMotionHold(c);
                        c.verifyTimer = 2.5;
                        c.verifyArmed.store(true);
                    } else {
                        LogInfo(c, "arrival: the teleport is done (" + Number(distance) + " m)");
                        c.retries = 0;
                    }
                }
            }
        }
        if (c.readTracedTarget.exchange(false)) {
            ClearTaskTarget(c,false);
            if (can_read) {
                c.readGeneration = player.generation;
                const auto status = c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, ReadTracedTargetCallback, &c);
                if (!Succeeded(status)) ClearTaskTarget(c,false);
                if (c.pendingTracedTarget.exchange(false)) {
                    if (!c.tracedTargetValid.load()) {
                        c.confirmReads = 0;
                        LogFailure(c, c.text.Text("log.no_traced_target", "No traced target position is available"));
                    } else if (c.confirmReads < 1 && c.lastMoveValid &&
                               std::abs(c.lastMoveTarget[0] - c.tracedTargetX.load()) < 2.0 &&
                               std::abs(c.lastMoveTarget[1] - c.tracedTargetY.load()) < 2.0 &&
                               std::abs(c.lastMoveTarget[2] - c.tracedTargetZ.load()) < 2.0) {
                        // The game can still answer with the step that was just finished. Read once
                        // more after a short wait and move on the answer of that read.
                        ++c.confirmReads;
                        LogInfo(c, "reached the target, reading it once more before moving");
                        c.pendingTracedTarget.store(true);
                        c.settleArmed.store(true);
                        c.settleTimer = 0.3;
                    } else {
                        c.confirmReads = 0;
                        c.teleportTracedTarget.store(true);
                    }
                }
            } else if (c.pendingTracedTarget.load()) {
                // The world is still being placed after the jump, so the read cannot happen yet. Keep
                // waiting instead of dropping the second half of the trip.
                c.awaitingRead.store(true);
                c.readDeadline = 20.0;
            } else {
                LogFailure(c, c.text.Text("error.tracked_unavailable", "Tracked target reading is unavailable"));
            }
        }
        if (c.readSideTarget.exchange(false)) {
            ClearTaskTarget(c,true);
            if (can_read) {
                c.readGeneration = player.generation;
                const auto status = c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, ReadSideTargetCallback, &c);
                if (!Succeeded(status)) ClearTaskTarget(c,true);
                if (c.pendingSideTarget.exchange(false)) {
                    if (c.sideTargetValid.load())
                        c.teleportSideTarget.store(true);
                    else
                        LogFailure(c, c.text.Text("log.no_traced_target", "No traced target position is available"));
                }
            } else {
                LogFailure(c, c.text.Text("error.tracked_unavailable", "Tracked target reading is unavailable"));
            }
        }
        if (c.readMarks.exchange(false)) {
            if (can_read) {
                c.readGeneration = player.generation;
                static_cast<void>(c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, ReadMarksCallback, &c));
            } else {
                LogFailure(c, c.text.Text("error.tracked_unavailable", "Tracked target reading is unavailable"));
            }
        }
        // A hotkey must work from a cold state, so it reads first and teleports from the result.
        if (c.hotkeyTracedTarget.exchange(false)) {
            c.pendingTracedTarget.store(true);
            c.readTracedTarget.store(true);
        }
        if (c.hotkeySideTarget.exchange(false)) {
            c.pendingSideTarget.store(true);
            c.readSideTarget.store(true);
        }
        if (c.teleportTracedTarget.exchange(false)) {
            const bool crossMap = c.tracedTargetCrossMap.load();

            LogInfo(c, crossMap ? "the traced task stands in another map"
                                 : "the traced task stands in the map of the player");
            if (crossMap && c.crossMapEnabled.load()) {
                // The task stands in another map. The game has to load that
                // map, so it is the game that takes the player there.
                c.transferTracedTarget.store(true);
            } else {
                const std::array<double, 3> position{c.tracedTargetX.load(), c.tracedTargetY.load(),
                                                     c.tracedTargetZ.load()};
                const auto tx = player.position[0] - position[0];
                const auto ty = player.position[1] - position[1];
                const auto tz = player.position[2] - position[2];
                const auto toTarget = std::sqrt(tx * tx + ty * ty + tz * tz);
                // A place that is where the player already stands is the step that was just finished:
                // the game has not published the next one yet, and moving there would go backwards.
                if (live && c.tracedTargetValid.load() && toTarget < 3.0 && c.retries < 2) {
                    ++c.retries;
                    LogInfo(c, "the place of the task is where the player stands, reading it again");
                    c.settleArmed.store(true);
                    c.settleTimer = 1.0;
                } else if (live && c.teleport && c.tracedTargetValid.load()) {
                    c.retries = 0;
                    if (!c.busy.load(std::memory_order_relaxed))
                        BeginMotionHold(c, player);
                    QueueToPosition(c, player, position);
                    if (!c.busy.load(std::memory_order_relaxed))
                        ReleaseMotionHold(c);
                    c.expected = position;
                    c.lastMoveTarget = position;
                    c.lastMoveValid = true;
                    c.verifyFrom = {player.position[0], player.position[1], player.position[2]};
                    c.verifyTimer = 2.5;
                    c.verifyArmed.store(true);
                } else {
                    LogFailure(c, c.text.Text("log.no_traced_target", "No traced target position is available"));
                }
            }
        }
        // Once the game has moved the player to the other map, read the target again there and let
        // the ordinary position teleport finish the trip.
        if (c.awaitingArrival.load()) {
            c.arrivalDeadline -= std::max(0.0, delta);
            c.arrivalTimer -= std::max(0.0, delta);
            if (c.arrivalDeadline <= 0.0) {
                c.awaitingArrival.store(false);
                LogInfo(c, "arrival: the map never changed");
            } else if (c.arrivalTimer <= 0.0) {
                c.arrivalTimer = 0.5;
                if (c.mapIl2cpp && c.mapIl2cpp->with_runtime_v2)
                    c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, PollMapCallback, &c);
                const auto now = c.currentMapId.load();
                const auto before = c.mapBeforeTransfer.load();
                if (now != 0 && before != 0 && now != before) {
                    c.awaitingArrival.store(false);
                    c.confirmTransfer.store(false);
                    c.awaitingRead.store(true);
                    c.readDeadline = 20.0;
                    LogInfo(c, "arrival: map " + std::to_string(before) + " -> " + std::to_string(now) +
                        ", the target is read once the player is readable");
                }
            }
        }
        if (c.transferTracedTarget.exchange(false)) {
            if (c.mapIl2cpp && c.mapIl2cpp->with_runtime_v2)
                c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, TransferTracedTargetCallback, &c);
            // The question of the game is looked for from the start, because
            // the player may press the button of the task at any moment.
            c.confirmDelay = 20.0;
            c.confirmWait_ = 1.0;
            c.jumpAttempts = 0;
            c.jumpTimer = 0.0;
            c.pageSeen = 0;
            c.jumpAnswered.store(false);
            c.confirmTransfer.store(true);
            c.mapBeforeTransfer.store(c.currentMapId.load());
            c.arrivalTimer = 1.0;
            c.arrivalDeadline = 120.0;
            c.awaitingArrival.store(true);
        }
        // The question of the game is looked for while the player is on the
        // way to the task. The player may need a moment to press the button
        // of the task, and the question of the game comes after that.
        if (c.confirmTransfer.load()) {
            c.confirmDelay -= std::max(0.0, delta);
            c.jumpTimer -= std::max(0.0, delta);
            if (c.confirmDelay <= 0.0) {
                c.confirmTransfer.store(false);
                LogInfo(c, "cross map: the game was not asked, so nothing was answered");
            } else if (c.confirmWait_ <= 0.0) {
                // The question of the game is looked for again and again,
                // because the player may need a moment for the button of the
                // task.
                c.confirmWait_ = 0.25;
                if (c.mapIl2cpp && c.mapIl2cpp->with_runtime_v2)
                    c.mapIl2cpp->with_runtime_v2(c.mapIl2cpp->user, ConfirmTransferCallback, &c);
            } else {
                c.confirmWait_ -= std::max(0.0, delta);
            }
        }
        if (c.teleportSideTarget.exchange(false)) {
            const std::array<double, 3> position{c.sideTargetX.load(), c.sideTargetY.load(), c.sideTargetZ.load()};
            if (live && c.teleport && c.sideTargetValid.load()) {
                if (!c.busy.load(std::memory_order_relaxed))
                    BeginMotionHold(c, player);
                QueueToPosition(c, player, position);
                if (!c.busy.load(std::memory_order_relaxed))
                    ReleaseMotionHold(c);
            } else {
                LogFailure(c, c.text.Text("log.no_traced_target", "No traced target position is available"));
            }
        }
        if (c.markTeleport.exchange(false)) {
            const std::array<double, 3> position{c.markX.load(), c.markY.load(), c.markZ.load()};
            if (live && c.teleport) {
                if (!c.busy.load(std::memory_order_relaxed))
                    BeginMotionHold(c, player);
                QueueToPosition(c, player, position);
                if (!c.busy.load(std::memory_order_relaxed))
                    ReleaseMotionHold(c);
            } else {
                LogFailure(c, c.text.Text("log.no_mark_target", "No saved map marker at that index"));
            }
        }
        if (c.teleportTracked.exchange(false)) {
            const auto target = c.tracked.load();
            if (target && TrackedPositionReady(*target) && live && c.teleport &&
                target->generation == player.generation)
                StartTrackedTeleport(c, player, *target);
        }
        if (c.mover.Busy()) {
            c.mover.Tick(player, c.entities, c.transforms);
            if (!c.mover.Busy()) {
                ReportMoveFailure(c, c.mover.Result().state);
                c.busy.store(false);
            }
        }
        if (const auto intent = c.intent.exchange({})) {
            if (intent->controlled)
                StartExtraMove(c, intent->move, player, intent->ground);
            else {
                c.mover.Apply(intent->move, player, c.entities, c.transforms);
                if (!c.mover.Busy()) {
                    ReportMoveFailure(c, c.mover.Result().state);
                    c.busy.store(false);
                }
            }
        }
        if (PlayerValid(player) && c.entities) {
            if (c.rescan.exchange(false)) {
                c.scanRemaining = 0.8;
                c.scanStep = 0.4;
            }
            if (c.tracking.load()) {
                c.trackingElapsed += std::max(0.0, delta);
                if (c.trackingElapsed >= 5) {
                    c.trackingElapsed = 0;
                    c.scanRemaining = 0.8;
                    c.scanStep = 0.4;
                }
            }
            if (c.scanRemaining > 0) {
                if (c.entities->set_want_labels)
                    c.entities->set_want_labels(c.entities->user, 1);
                c.scanRemaining -= std::max(0.0, delta);
                c.scanStep += std::max(0.0, delta);
                if (c.scanStep >= 0.4) {
                    c.scanStep = 0;
                    auto frame = std::make_shared<EntityFrame>();
                    frame->player = player;
                    ReadEntities(c.entities, *frame, 128, true);
                    c.gameIdentities = std::make_shared<EntityIdentities>(c.mover.Capture(*frame));
                    c.gameRoles = std::move(frame);
                }
            }
        }
        auto model = std::make_shared<Model>();
        model->player = player;
        model->roles = c.gameRoles;
        model->identities = c.gameIdentities;
        c.model.store(std::move(model));
    } catch (...) {
    }
}
void DrawManualTab(Context& c, const Model* model, bool live, bool available) {
    auto& s = c.settings;
    const auto* ui = c.ui;
    if (live)
        ui->text(ui->user,
                 StringView(Format(c.text, "snapshot.current", "Current world pivot: ({0}, {1}, {2})",
                                   {Number(model->player.position[0]), Number(model->player.position[1]),
                                    Number(model->player.position[2])})));
    DrawToggle(c,"settings.relative","Relative to the current world pivot",&Settings::relative);
    ui->input_double(ui->user, StringView(c.text.Text("settings.x", "X")), &s.position[0], 0, 0);
    ui->input_double(ui->user, StringView(c.text.Text("settings.y", "Y (up)")), &s.position[1], 0, 0);
    ui->input_double(ui->user, StringView(c.text.Text("settings.z", "Z")), &s.position[2], 0, 0);
    if (ui->button_enabled(ui->user,
                           StringView(c.text.Text("action.use_current", "Use current world position")), 0, 0,
                           live)) {
        s.relative = 0;
        c.effective.relative = 0;
        std::copy(model->player.position, model->player.position + 3, s.position.begin());
    }
    DrawToggle(c,"settings.snap-ground","Snap to ground",&Settings::snapGround);
    DrawToggle(c,"settings.set_rotation","Also set world rotation",&Settings::setRotation);
    if (s.setRotation) {
        ui->input_double(ui->user, StringView(c.text.Text("settings.rx", "Euler X (degrees)")),
                         &s.rotation[0], 0, 0);
        ui->input_double(ui->user, StringView(c.text.Text("settings.ry", "Euler Y (degrees)")),
                         &s.rotation[1], 0, 0);
        ui->input_double(ui->user, StringView(c.text.Text("settings.rz", "Euler Z (degrees)")),
                         &s.rotation[2], 0, 0);
    }
    if (ui->button_enabled(ui->user, StringView(c.text.Text("action.teleport", "Teleport controlled player")),
                           0, 0, available && c.teleport))
        Queue(c, *model, model->player.entity_id, true);
    ui->separator(ui->user);
    ui->text(ui->user, StringView(c.text.Text("roles.title", "Other player and role entities")));
    DrawToggle(c,"settings.track_roles","Track roles every 5 seconds",&Settings::trackRoles);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("roles.rescan", "Refresh role list")), 0, 0,
                           live && c.entities))
        c.rescan.store(true);
    ui->input_uint32(ui->user, StringView(c.text.Text("settings.page_size", "Rows per page")), &s.pageSize, 1,
                     4);
    s.pageSize = std::clamp(s.pageSize, 1u, 64u);
    const auto roles = model ? model->roles : nullptr;
    if (roles) {
        const auto count = roles->rows.size();
        const auto pages = std::max<std::size_t>(1, (count + s.pageSize - 1) / s.pageSize);
        const auto page = std::min<std::size_t>(s.page, pages - 1);
        ui->text(ui->user, StringView(Format(
                               c.text, "roles.page", "Page {0}/{1}; {2} role entities",
                               {std::to_string(page + 1), std::to_string(pages), std::to_string(count)})));
        for (std::size_t index = page * s.pageSize; index < std::min(count, (page + 1) * s.pageSize);
             ++index) {
            const auto& row = roles->rows[index];
            if (live && row.entity.entity_id == model->player.entity_id)
                continue;
            const auto id = std::to_string(row.entity.entity_id);
            const auto label = row.label.empty() ? c.text.Text("roles.unnamed", "Unnamed role") : row.label;
            ui->text(ui->user, StringView(label));
            const auto button = c.text.Label("roles.move", "Move this role", "role-" + id);
            const bool valid = (row.entity.flags & CABBIRD_UNITY_ENTITY_V1_VALID) &&
                               !(row.entity.flags & CABBIRD_UNITY_ENTITY_V1_STALE) && row.entity.entity_data;
            if (ui->button_enabled(ui->user, StringView(button), 0, 0,
                                   available && c.transforms && c.mover.Available() && valid &&
                                       model->identities && model->identities->contains(row.entity.entity_id)))
                Queue(c, *model, row.entity.entity_id, false);
        }
        if (ui->button_enabled(ui->user, StringView(c.text.Text("table.previous", "Previous page")), 0, 0,
                               page > 0))
            s.page = static_cast<std::uint32_t>(page - 1);
        if (ui->button_enabled(ui->user, StringView(c.text.Text("table.next", "Next page")), 0, 0,
                               page + 1 < pages))
            s.page = static_cast<std::uint32_t>(page + 1);
    }
}
std::string TrackedStateText(Context& c, TrackedTarget::Status status) {
    switch (status) {
    case TrackedTarget::Status::Tracking:
        return c.text.Text("tracked.state.tracking", "Tracking");
    case TrackedTarget::Status::Idle:
        return c.text.Text("tracked.state.idle", "Not tracking");
    case TrackedTarget::Status::Failed:
        return c.text.Text("tracked.state.failed", "Read failed");
    case TrackedTarget::Status::NotRead:
        break;
    }
    return c.text.Text("tracked.state.not_read", "Not read");
}
void DrawTrackedTab(Context& c, const Model* model, bool live, bool available) {
    const auto* ui = c.ui;
    const auto target = c.tracked.load();
    const auto empty = c.text.Text("value.empty", "-");
    const bool tracking = target && target->status == TrackedTarget::Status::Tracking;
    const bool can_read = live && c.mapIl2cpp;
    const bool can_teleport = available && c.teleport != nullptr && model != nullptr;
    const auto section = [&](const char* key, const char* fallback) {
        ui->text(ui->user, StringView(c.text.Text(key, fallback)));
    };

    // Built-in traced object: whatever the game itself is tracking as a node.
    section("tracked.section_tracked", "Tracked object");
    if (ui->button_enabled(ui->user,
                           StringView(c.text.Text("tracked.read", "Read tracked target position")), 0, 0,
                           can_read))
        c.readTracked.store(true);
    ui->text(ui->user, StringView(Format(c.text, "tracked.name", "Name: {0}",
                                         {target && !target->name.empty() ? target->name : empty})));
    const auto position = tracking
                              ? Format(c.text, "tracked.position_value", "({0}, {1}, {2})",
                                       {Number(target->position[0]), Number(target->position[1]),
                                        Number(target->position[2])})
                              : empty;
    ui->text(ui->user, StringView(Format(c.text, "tracked.position", "Position: {0}", {position})));
    const auto node = tracking
                          ? Format(c.text, "tracked.node", "Node: id {0} / type {1} / map {2} / scene {3}",
                                   {std::to_string(target->id), std::to_string(target->node_type),
                                    std::to_string(target->world_map_id), std::to_string(target->scene_id)})
                          : Format(c.text, "tracked.node_none", "Node: {0}", {empty});
    ui->text(ui->user, StringView(node));
    ui->text(ui->user,
             StringView(Format(c.text, "tracked.state", "State: {0}",
                               {TrackedStateText(c, target ? target->status : TrackedTarget::Status::NotRead)})));
    const bool target_ready = tracking && model != nullptr && TrackedPositionReady(*target) &&
                              target->generation == model->player.generation;
    if (ui->button_enabled(
            ui->user,
            StringView(c.text.Text("tracked.teleport", "Teleport controlled player to tracked target")), 0, 0,
            can_teleport && target_ready))
        c.teleportTracked.store(true);

    ui->separator(ui->user);
    // The main-line task is always traced; a side task only when picked. Each resolves through its
    // own trace info, so they get their own read, teleport and hotkey.
    const auto target_row = [&](bool side) {
        const auto task = side ? c.sideTargetTask.load() : c.tracedTargetTask.load();
        const bool valid = side ? c.sideTargetValid.load() : c.tracedTargetValid.load();
        const auto name = side ? c.sideTargetName.load() : c.tracedTargetName.load();
        const auto label = name && !name->empty() ? *name : std::string();
        if (valid && !label.empty()) {
            ui->text(ui->user,
                     StringView(Format(c.text, "tracked.target_line_named",
                                       "Traced task {0} \u300c{1}\u300d: ({2}, {3}, {4})",
                                       {std::to_string(task), label,
                                        Number(side ? c.sideTargetX.load() : c.tracedTargetX.load()),
                                        Number(side ? c.sideTargetY.load() : c.tracedTargetY.load()),
                                        Number(side ? c.sideTargetZ.load() : c.tracedTargetZ.load())})));
        } else if (valid) {
            ui->text(ui->user,
                     StringView(Format(c.text, "tracked.target_line", "Traced task {0}: ({1}, {2}, {3})",
                                       {std::to_string(task),
                                        Number(side ? c.sideTargetX.load() : c.tracedTargetX.load()),
                                        Number(side ? c.sideTargetY.load() : c.tracedTargetY.load()),
                                        Number(side ? c.sideTargetZ.load() : c.tracedTargetZ.load())})));
        } else if (task > 0) {
            ui->text(ui->user,
                     StringView(Format(c.text, "tracked.target_line_only",
                                       "Traced task {0}: position unavailable", {std::to_string(task)})));
        } else {
            ui->text(ui->user, StringView(c.text.Text("tracked.target_none", "No target read yet")));
        }
        // The task stands in another map, so the game has to take the player
        // there. The game asks the player first; the plugin answers that
        // question by itself.
        if (!side && c.tracedTargetCrossMap.load() && valid)
            ui->text(ui->user, StringView(c.text.Text("tracked.other_map", "The task stands in another map")));
        if (ui->button_enabled(
                ui->user,
                StringView(c.text.Text(side ? "tracked.teleport_side" : "tracked.teleport_target",
                                       "Teleport to traced target")),
                0, 0, can_teleport && valid))
            (side ? c.teleportSideTarget : c.teleportTracedTarget).store(true);
    };

    // Whether the game is asked to take the player to another map.
    DrawToggle(c,"settings.cross_map","Let the game take the player to another map",&Settings::crossMap);

    section("tracked.section_main_task", "Main task target");
    if (ui->button_enabled(ui->user, StringView(c.text.Text("tracked.read_main_task", "Read main task")), 0, 0,
                           can_read))
        c.readTracedTarget.store(true);
    target_row(false);

    section("tracked.section_side_task", "Side task target");
    if (ui->button_enabled(ui->user, StringView(c.text.Text("tracked.read_side_task", "Read side task")), 0, 0,
                           can_read))
        c.readSideTarget.store(true);
    target_row(true);

    ui->separator(ui->user);
    // Player-placed map markers live in MapStore.m_markInfoDic, which the node reader never sees.
    section("tracked.section_marks", "Map markers");
    {
        const auto hereMap = c.currentMapId.load();
        ui->text(ui->user,
                 StringView(Format(c.text, "tracked.current_map", "Current map: {0}",
                                   {hereMap != 0 ? std::to_string(hereMap) : empty})));
    }
    if (ui->button_enabled(ui->user, StringView(c.text.Text("tracked.read_marks", "Read map markers")), 0, 0,
                           can_read))
        c.readMarks.store(true);
    const auto marks = c.marks.load();
    if (marks && !marks->empty()) {
        ui->text(ui->user, StringView(Format(c.text, "tracked.marks_count", "Map markers: {0}",
                                             {std::to_string(marks->size())})));
        CabbirdUnityPlayerSnapshotV1 here = model != nullptr ? model->player : ReadPlayer(c.player);
        if (!PlayerValid(here)) here = ReadPlayer(c.player);
        // A marker's map id is the scene's id times 1000 (observed: scene 101 -> 101000), which the
        // scene id alone does not equal. Use that relationship only when at least one marker agrees,
        // so a wrong guess degrades to "every marker is usable" instead of hiding all of them.
        const auto currentScene = c.currentMapId.load();
        const auto on_this_map = [&](const MapMark& mark) {
            return currentScene == 0 || mark.map_id == currentScene || mark.map_id / 1000u == currentScene;
        };
        bool any_here{};
        for (const auto& mark : *marks) {
            if (on_this_map(mark)) {
                any_here = true;
                break;
            }
        }
        const bool separate_maps = currentScene != 0 && any_here;
        const bool has_player = PlayerValid(here);
        std::vector<std::pair<double, MapMark>> ordered;
        ordered.reserve(marks->size());
        for (const auto& mark : *marks) {
            if (separate_maps && !on_this_map(mark)) {
                ordered.emplace_back(-1.0, mark);
                continue;
            }
            const auto dx = mark.position[0] - (has_player ? here.position[0] : 0.0);
            const auto dy = mark.position[1] - (has_player ? here.position[1] : 0.0);
            const auto dz = mark.position[2] - (has_player ? here.position[2] : 0.0);
            ordered.emplace_back(std::sqrt(dx * dx + dy * dy + dz * dz), mark);
        }
        std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right) {
            const bool usable_left = left.first >= 0.0;
            const bool usable_right = right.first >= 0.0;
            if (usable_left != usable_right)
                return usable_left;
            return usable_left && left.first < right.first;
        });
        const auto shown = std::min<std::size_t>(ordered.size(), 12);
        for (std::size_t index{}; index < shown; ++index) {
            const auto& entry = ordered[index];
            auto label = Format(c.text, "tracked.mark_entry", "{0}. [map {1}] {2} ({3}, {4}, {5})",
                                {std::to_string(index + 1), std::to_string(entry.second.map_id),
                                 entry.second.notes.empty() ? empty : entry.second.notes,
                                 Number(entry.second.position[0]), Number(entry.second.position[1]),
                                 Number(entry.second.position[2])});
            if (entry.first >= 0.0 && has_player)
                label += " " + Format(c.text, "tracked.mark_distance", "{0} m", {Number(entry.first)});
            else if (entry.first < 0.0)
                label += " " + c.text.Text("tracked.mark_other_map", "(another map)");
            ui->text(ui->user, StringView(label));
            if (ui->same_line)
                ui->same_line(ui->user, 0.0f, 8.0f);
            std::string button = c.text.Text("tracked.teleport_mark", "Teleport");
            button += "###player-teleport.mark." + std::to_string(entry.second.map_id) + "." +
                std::to_string(entry.second.mark_id);
            // A marker in another map has no valid position here, so its button stays disabled.
            if (ui->button_enabled(ui->user, StringView(button), 0, 0,
                                   can_teleport && entry.first >= 0.0)) {
                c.markX.store(static_cast<float>(entry.second.position[0]));
                c.markY.store(static_cast<float>(entry.second.position[1]));
                c.markZ.store(static_cast<float>(entry.second.position[2]));
                c.markTeleport.store(true);
            }
        }
    }
}
void DrawMapTab(Context& c, bool available) {
    const auto* ui = c.ui;
    DrawToggle(c, "settings.ctrl-map-click", "Ctrl + left click to teleport on the world map", &Settings::ctrlMapClick);
    DrawToggle(c,"settings.close-map","Close map after teleport",&Settings::closeMap);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("action.map-cursor", "Teleport to map cursor")),
                           0, 0, available && c.mapIl2cpp)) c.mapTeleport.store(true);

}
void DrawPointsTab(Context& c, bool live, bool available) {
    const auto* ui = c.ui;
    if (!ui->input_text) return;
    ui->input_text(ui->user, StringView(c.text.Text("points.name", "Point name")),
                   c.pointName.data(), c.pointName.size(), 0);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("points.save", "Save current position")),
                           0, 0, live))
        c.savePointName.store(std::make_shared<const std::string>(c.pointName.data()));
    ui->separator(ui->user);
    ui->input_text(ui->user, StringView(c.text.Text("points.file", "Relative point file (.json / .tp)")),
                   c.pointFile.data(), c.pointFile.size(), 0);
    c.settings.pointFile = c.pointFile.data();
    const bool file_available = !c.fileBusy.load() && c.storage && c.scheduler;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("points.import", "Import points")),
                           0, 0, file_available)) QueuePointFile(c, PointFileOperation::Import);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    const auto points = c.savedPoints.Snapshot();
    if (ui->button_enabled(ui->user, StringView(c.text.Text("points.export", "Export points")),
                           0, 0, file_available && !points->empty())) QueuePointFile(c, PointFileOperation::Export);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("points.directory", "Open point directory")),
                           0, 0, file_available && !c.stateDirectory.empty()))
        QueuePointFile(c, PointFileOperation::OpenDirectory);
    ui->separator(ui->user);
    if (ui->input_text(ui->user, StringView(c.text.Text("points.filter", "Filter points")),
                        c.pointFilter.data(), c.pointFilter.size(), 0)) c.settings.pointPage = 0;
    c.settings.pointFilter = c.pointFilter.data();
    std::vector<std::size_t> matches;
    for (std::size_t i = 0; i < points->size(); ++i)
        if (c.settings.pointFilter.empty() || (*points)[i].name.find(c.settings.pointFilter) != std::string::npos)
            matches.push_back(i);
    const auto pages = std::max<std::size_t>(1, (matches.size() + 7) / 8);
    c.settings.pointPage = static_cast<std::uint32_t>(std::min<std::size_t>(c.settings.pointPage, pages - 1));
    const auto begin = static_cast<std::size_t>(c.settings.pointPage) * 8;
    for (auto i = begin; i < std::min(matches.size(), begin + 8); ++i) {
        const auto& point = (*points)[matches[i]];
        ui->text(ui->user, StringView(Format(c.text, "points.row", "{0} [map {1}] ({2}, {3}, {4})",
            {point.name, std::to_string(point.scene), Number(point.position[0]), Number(point.position[1]),
             Number(point.position[2])})));
        const auto id = "point-" + std::to_string(matches[i]);
        if (ui->button_enabled(ui->user, StringView(c.text.Label("points.teleport", "Teleport", id)),
                               0, 0, available)) c.savedTeleport.store(std::make_shared<const player_teleport::SavedPoint>(point));
        if (ui->same_line) ui->same_line(ui->user, 0, 8);
        if (ui->button_enabled(ui->user, StringView(c.text.Label("points.delete", "Delete", id + "-delete")), 0, 0, 1)) {
            try { c.savedPoints.Remove(point); c.extraError.store({}); }
            catch (const std::exception& error) { ExtraFailure(c, error.what()); }
        }
    }
    if (ui->button_enabled(ui->user, StringView(c.text.Text("table.previous", "Previous page")),
                           0, 0, c.settings.pointPage > 0)) --c.settings.pointPage;
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("table.next", "Next page")),
                           0, 0, c.settings.pointPage + 1 < pages)) ++c.settings.pointPage;
}
void DrawContent(Context& c) {
    auto& s = c.settings;
    const auto* ui = c.ui;
    Window window(ui, c.text.Label("window.title", "Player Teleport", "player-teleport"), s.width, s.height,
                  c.windowInitialized);
    if (!window) { c.hotkeys.CancelCapture(); return; }
    if (const auto error = c.extraError.load())
        ui->text(ui->user, StringView(Format(c.text, "error.operation", "Operation failed: {0}", {*error})));
    const auto model = c.model.load();
    const bool live = model && PlayerValid(model->player);
    const bool available = live && !c.busy.load();
    const bool tabs = ui->begin_tab_bar && ui->begin_tab_item && ui->end_tab_item && ui->end_tab_bar;
    if (tabs) {
        bool hotkeysDrawn{};
        const int bar = ui->begin_tab_bar(ui->user, StringView("player-teleport.tabs"), 0);
        if (bar != 0) {
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.manual", "Manual teleport")),
                                   nullptr, 0, 1) != 0) {
                DrawManualTab(c, model.get(), live, available);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.tracked", "Tracked target")),
                                   nullptr, 0, 1) != 0) {
                DrawTrackedTab(c, model.get(), live, available);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.map", "Map cursor")), nullptr, 0, 1)) {
                DrawMapTab(c, available && c.teleport);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.points", "Saved points")), nullptr, 0, 1)) {
                DrawPointsTab(c, live, available && c.teleport);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user,StringView(c.text.Text("tab.hotkeys","Hotkeys")),nullptr,0,1)) {
                hotkeysDrawn = true;
                c.hotkeys.Draw(ui);
                ui->end_tab_item(ui->user);
            }
            ui->end_tab_bar(ui->user);
        }
        if (!hotkeysDrawn) c.hotkeys.CancelCapture();
        return;
    }
    DrawManualTab(c, model.get(), live, available);
    ui->separator(ui->user);
    DrawTrackedTab(c, model.get(), live, available);
    ui->separator(ui->user);
    DrawMapTab(c, available && c.teleport);
    ui->separator(ui->user);
    DrawPointsTab(c, live, available && c.teleport);
    ui->separator(ui->user);
    c.hotkeys.Draw(ui);
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        std::scoped_lock lock(c.settingsMutex);
        const auto before = c.settings;
        DrawContent(c);
        if (c.settings != before) SaveSettingsLocked(c);
    } catch (...) {
    }
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        if (!UiAvailable(c->ui))
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->config.Bind(host, "player-teleport-settings", Schema());
        if (!Succeeded(status))
            return status;
        try {
            if (const auto json = c->config.Read()) {
                const auto loaded = json->get<Settings>();
                if (Valid(loaded))
                    c->settings = loaded;
            }
        } catch (...) {
        }
        c->effective = c->settings;
        PublishEffectiveLocked(*c);
        const auto clickService = cabbird::sdk::Host(host).Query<CabbirdInputServiceV1>(CABBIRD_INPUT_SERVICE_V1_ID);
        if (clickService && clickService->struct_size >= sizeof(CabbirdInputServiceV1)) c->clickInput = clickService.get();
        const auto hotkeyStatus = BindFeatureHotkeys(*c,host);
        if (!Succeeded(hotkeyStatus)) return hotkeyStatus;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host,CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto points_status = c->savedPoints.Bind(host);
        if (!Succeeded(points_status)) return points_status;
        c->storage = Query<CabbirdStorageServiceV1>(host, CABBIRD_STORAGE_SERVICE_V1_ID);
        c->scheduler = Query<CabbirdSchedulerServiceV1>(host, CABBIRD_SCHEDULER_SERVICE_V1_ID);
        if (!c->storage || !c->storage->read || !c->storage->write_atomic ||
            !c->scheduler || !c->scheduler->schedule) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto ground_profile = cabbird::sdk::LoadProfile(cabbird::sdk::Host(host), "compatibility.profile.json",
            {"ap", "GameAssembly.dll", "il2cpp", "player-teleport-ground-v1"});
        if (ground_profile) {
            try {
                const auto mask = ground_profile.value().Value("collisionMask", INT32_MAX);
                if (!mask) throw std::runtime_error("Ground collision mask must include a physics layer");
                c->collisionMask = static_cast<std::int32_t>(mask);
            } catch (const std::exception& error) { c->groundProfileError = error.what(); }
        } else c->groundProfileError = ground_profile.error();
        if (const auto* state = Query<CabbirdPluginStateServiceV1>(host, CABBIRD_PLUGIN_STATE_SERVICE_V1_ID);
            state && state->directory) {
            std::size_t size{};
            if (Succeeded(state->directory(state->user, nullptr, &size)) && size <= 32768) {
                std::string path(size, '\0');
                if (Succeeded(state->directory(state->user, path.data(), &size)) && size <= path.size()) {
                    path.resize(size);
                    while (!path.empty() && path.back() == '\0') path.pop_back();
                    c->stateDirectory = std::move(path);
                }
            }
        }
        std::copy(c->settings.pointFile.begin(), c->settings.pointFile.end(), c->pointFile.begin());
        std::copy(c->settings.pointFilter.begin(), c->settings.pointFilter.end(), c->pointFilter.begin());
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        if (c->player && !c->player->snapshot)
            c->player = nullptr;
        c->teleport =
            Query<CabbirdUnityPlayerTeleportServiceV1>(host, CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID);
        if (c->teleport && (!c->teleport->teleport || !c->teleport->state))
            c->teleport = nullptr;
        c->entities = Query<CabbirdUnityEntitiesServiceV1>(host, CABBIRD_UNITY_ENTITIES_SERVICE_V1_ID);
        if (c->entities && (!c->entities->lookup || !c->entities->entity_count || !c->entities->entity_at))
            c->entities = nullptr;
        c->transforms = Query<CabbirdUnityTransformServiceV1>(host, CABBIRD_UNITY_TRANSFORM_SERVICE_V1_ID);
        if (c->transforms && (!c->transforms->resolve || !c->transforms->position))
            c->transforms = nullptr;
        const auto extended = cabbird::sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V1_ID, 2);
        if (extended && extended->struct_size >= sizeof(CabbirdIl2CppServiceV2) && extended->with_runtime_v2)
            c->mapIl2cpp = extended.get();
        c->motion = Query<CabbirdUnityPlayerMotionServiceV1>(host, CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID);
        if (c->motion && (!c->motion->acquire || !c->motion->release))
            c->motion = nullptr;
        if (!c->mapIl2cpp)
            LogFailure(*c, c->text.Text("error.tracked_unavailable", "Tracked target reading is unavailable"));
        c->mover.Bind(host);
        if (!c->player || !c->teleport || !c->entities || !c->transforms || !c->mover.Available())
            LogFailure(*c, c->text.Text("error.services", "Player teleport services unavailable"));
        const auto cleanupStatus = c->lifecycle->register_stop_cleanup(c->lifecycle->user,Cleanup,c.get(),&c->cleanup);
        if (!Succeeded(cleanupStatus)) return cleanupStatus;
        *output = c.release();
        return cabbird::sdk::Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL Start(void*) noexcept {
    return cabbird::sdk::Ok();
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        ReleaseMotionHold(c);
        const bool hotkeysSaved = c.hotkeys.Stop();
        const bool pointsSaved = c.savedPoints.Stop();
        const bool settingsSaved = c.config.Stop();
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user,c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        if (hotkeysSaved && pointsSaved && settingsSaved) return cabbird::sdk::Ok();
        LogFailure(c,c.text.Text("error.save","Could not save player teleport settings"));
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {
    }
}
}  // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d),
          CABBIRD_PLUGIN_API_V1_MAJOR,
          CABBIRD_PLUGIN_API_V1_MINOR,
          cabbird::sdk::StringView("cabbird.player-teleport"),
          cabbird::sdk::StringView("Player Teleport"),
          cabbird::sdk::StringView("Cabbird"),
          cabbird::sdk::StringView("1.3.2"),
          Load,
          Start,
          Stop,
          Unload,
          Update,
          Draw};
    return cabbird::sdk::Ok();
}
