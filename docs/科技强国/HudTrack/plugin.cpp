// Visual Range Tracker (视距追踪) - reads target coordinates from game memory and
// drives the game's own HUD tracking icons with per-category toggles.
//
// 0.1.0: first tracking pipeline (KiboEgg multi-target via explore trace) + probe module round 3. One-shot IL2CPP shape exports (cabbird.unity.dump) for the
// HUD/map-tracking classes plus runtime probes for enum values, MapStore tracking
// methods and per-type object counts. Settings UI unchanged from 0.0.0.
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/plugin.h"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/ui_resources.h"
#include "cabbird/sdk/services/unity.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace cabbird::sdk;
using Runtime = il2cpp::Context;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Json = nlohmann::json;

constexpr std::uint32_t kSchemaVersion = 1;
constexpr const char* kSchemaId = "hud-track-settings";

CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }

struct Settings {
    int probe{1}; // one-shot probe module; config-only, not a user-facing category
    int specialKibo{1};
    int kiboEgg{1};
    int randomChest{};
    int chestNormal{};
    int chestGold{};
    int chestPuzzle{};
    int kiboPuzzle{};
    int exploreChallenge{};
    int wumi{};
    int xinglv{};
    int starVein{};
    int buildBoost{};
    int strongEnemy{};
    int photoPoint{};
    bool operator==(const Settings&) const = default;
};
struct FieldRef {
    const char* name;
    const char* key;
    const char* english;
    int Settings::* member;
};

constexpr FieldRef kFields[]{
    {"specialKibo", "toggle.special-kibo", "Special Kibo", &Settings::specialKibo},
    {"kiboEgg", "toggle.kibo-egg", "Kibo Egg", &Settings::kiboEgg},
    {"randomChest", "toggle.random-chest", "Random Chest", &Settings::randomChest},
    {"chestNormal", "toggle.chest-normal", "Normal Chest", &Settings::chestNormal},
    {"chestGold", "toggle.chest-gold", "Gold Chest", &Settings::chestGold},
    {"chestPuzzle", "toggle.chest-puzzle", "Puzzle Chest", &Settings::chestPuzzle},
    {"kiboPuzzle", "toggle.kibo-puzzle", "Kibo Puzzle", &Settings::kiboPuzzle},
    {"exploreChallenge", "toggle.explore-challenge", "Explore Challenge", &Settings::exploreChallenge},
    {"wumi", "toggle.wumi", "Wumi", &Settings::wumi},
    {"xinglv", "toggle.xinglv", "Xinglv", &Settings::xinglv},
    {"starVein", "toggle.star-vein", "Star Vein", &Settings::starVein},
    {"buildBoost", "toggle.build-boost", "Build Boost", &Settings::buildBoost},
    {"strongEnemy", "toggle.strong-enemy", "Strong Enemy", &Settings::strongEnemy},
    {"photoPoint", "toggle.photo-point", "Photo Point", &Settings::photoPoint},
};

Json ToggleSchema() { return {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}; }

Json Schema() {
    Json properties = Json::object();
    Json required = Json::array();
    properties["probe"] = ToggleSchema();
    required.push_back("probe");
    for (const auto& field : kFields) {
        properties[field.name] = ToggleSchema();
        required.push_back(field.name);
    }
    return {{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
        {"additionalProperties", false}};
}

Json Serialize(const Settings& value) {
    Json document = Json::object();
    document["probe"] = value.probe;
    for (const auto& field : kFields) document[field.name] = value.*field.member;
    return document;
}

bool Valid(const Settings& value) {
    if (value.probe != 0 && value.probe != 1) return false;
    for (const auto& field : kFields) {
        const int flag = value.*field.member;
        if (flag != 0 && flag != 1) return false;
    }
    return true;
}

// Minimal config store: schema registration plus atomic writes from Game tick.
class ConfigStore {
public:
    bool Bind(const CabbirdHostApiV1* host, std::string_view id, const Json& schema) {
        const auto config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID);
        if (!config || !config->register_schema || !config->read || !config->write_atomic) return false;
        config_ = config.get();
        id_ = std::string(id);
        const auto text = schema.dump();
        CabbirdGenerationHandleV1 handle{};
        return Succeeded(config_->register_schema(config_->user, StringView(id_), kSchemaVersion,
            {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, &handle));
    }
    std::optional<Json> Read() const {
        if (!config_) return std::nullopt;
        std::size_t size{};
        std::uint32_t version{};
        if (!Succeeded(config_->read(config_->user, StringView(id_), &version, {nullptr, 0}, &size)) ||
            version != kSchemaVersion || size == 0 || size > 64 * 1024)
            return std::nullopt;
        std::vector<std::uint8_t> bytes(size);
        if (!Succeeded(config_->read(config_->user, StringView(id_), &version,
                {bytes.data(), bytes.size()}, &size)) ||
            version != kSchemaVersion || size > bytes.size())
            return std::nullopt;
        return Json::parse(bytes.begin(), bytes.begin() + size);
    }
    bool Write(const Json& value) {
        if (!config_ || !config_->write_atomic) return false;
        const auto text = value.dump();
        return Succeeded(config_->write_atomic(config_->user, StringView(id_), kSchemaVersion,
            {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}));
    }

private:
    const CabbirdConfigServiceV1* config_{};
    std::string id_;
};

// Probe module: one IL2CPP shape export per class filter, queued from Render and
// polled from the Game tick. Output lands in C:\hud-track-probe\ outside the
// watched plugin directory (writing inside it re-triggers package reloads).
constexpr std::array<const char*, 9> kDumpFilters{
    "WorldHud", "NodeTargetInfo", "MapNodeBase", "KiboTrackNodeInfo", "KiboEgg", "MapKiboNode",
    "ScreenGuide", "WorldInteractHUD", "WorldScreenHud"};
constexpr std::array<const char*, 5> kDumpFiltersRound2{
    "BaseStore", "EventAdapter", "UIManager", "MapGuideExploreNodeItem", "GuidePointItem"};
constexpr std::array<const char*, 2> kDumpFiltersRound4{"MainCityGuidePoint", "LImage"};
constexpr std::array<const char*, 4> kDumpFiltersRound5{
    "mapSievingType", "MapKiboEggNode", "MapChestNode", "TDWorldmap"};
constexpr std::array<const char*, 3> kDumpFiltersRound3{
    "MapGuideNodeItem", "TDWorldFilterMark", "MainCityGuidePoint"};

std::size_t DumpFilterCount() { return kDumpFilters.size() + kDumpFiltersRound2.size() + kDumpFiltersRound3.size() + kDumpFiltersRound4.size() + kDumpFiltersRound5.size(); }

const char* DumpFilter(std::size_t index) {
    if (index < kDumpFilters.size()) return kDumpFilters[index];
    index -= kDumpFilters.size();
    if (index < kDumpFiltersRound2.size()) return kDumpFiltersRound2[index];
    index -= kDumpFiltersRound3.size();
    if (index < kDumpFiltersRound4.size()) return kDumpFiltersRound4[index];
    return kDumpFiltersRound5[index - kDumpFiltersRound4.size()];
}

struct TrackRuntime;

struct Context {
    Localizer text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdSchedulerServiceV1* scheduler{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityDumpServiceV1* dump{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{};
    CabbirdGenerationHandleV1 cleanup{};
    ConfigStore config;
    Settings settings;
    std::mutex settingsMutex;
    bool pendingSave{};
    Json pendingDocument;
    std::atomic_bool running{};
    std::filesystem::path probeDirectory;
    std::size_t dumpIndex{0};
    bool dumpRequested{};
    bool runtimeProbed{};
    std::atomic_bool probeFailed{};
    std::unique_ptr<TrackRuntime> track;
};

void LogLine(Context& c, std::uint32_t level, std::string message) noexcept {
    if (!c.core || !c.core->log) return;
    try {
        c.core->log(c.core->user, level, StringView(message));
    } catch (...) {}
}

void LogInfo(Context& c, std::string message) noexcept { LogLine(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::move(message)); }
void LogWarning(Context& c, std::string message) noexcept { LogLine(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::move(message)); }

// --- probe: runtime (Game domain, with_runtime_v2) ---------------------------

std::optional<std::int32_t> EnumValue(const Runtime& r, CabbirdIl2CppClassV1* cls, const char* name) {
    const auto& api = r.Functions();
    auto* field = r.FindField(cls, name);
    if (!field || !(api.il2cpp_field_get_flags(field) & 0x10U)) return std::nullopt;
    std::int32_t value{};
    api.il2cpp_field_static_get_value(field, &value);
    return value;
}

std::int32_t ListCount(const Runtime& r, Object* list) {
    if (!list) return -1;
    const auto* count = r.FindMethod(r.Functions().il2cpp_object_get_class(list), "get_Count", 0);
    if (!count) return -1;
    Object* result{};
    if (!r.Invoke(count, list, nullptr, &result) || !result) return -1;
    return *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(result));
}

const Method* ResolveMethod(const Runtime& r, CabbirdIl2CppClassV1* cls, const char* name, int argc) {
    return cls ? r.FindMethod(cls, name, argc) : nullptr;
}

CabbirdIl2CppClassV1* ObjectTypeClass(const Runtime& r) {
    return r.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "EWorldObjectType");
}

std::string ReadStringField(const Runtime& r, Object* object, const char* name) {
    if (!object) return {};
    auto* field = r.FindField(r.Functions().il2cpp_object_get_class(object), name);
    if (!field) return {};
    Object* value{};
    r.Functions().il2cpp_field_get_value(object, field, &value);
    return r.ReadString(value).value_or(std::string{});
}

std::int32_t ReadIntField(const Runtime& r, Object* object, const char* name) {
    if (!object) return 0;
    auto* field = r.FindField(r.Functions().il2cpp_object_get_class(object), name);
    if (!field) return 0;
    std::int32_t value{};
    r.Functions().il2cpp_field_get_value(object, field, &value);
    return value;
}

void RuntimeProbe(Context& c, const Runtime& r, const CabbirdIl2CppApiV2& api2) {
    std::string detail;
    try {
        // 1. EWorldObjectType numeric values (the dump text omits enum constants).
        if (auto* objectType = r.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "EWorldObjectType")) {
            static constexpr std::array<const char*, 22> names{"Chest", "KiboEgg", "ChestWooden",
                "ChestSilver", "ChestIron", "ChestGold", "PuzzleChestItem", "PuzzleItem", "Wumi",
                "Oculus", "AffixBoss", "FixedEnemies", "RandomEnemies", "ChestEnemies", "Item",
                "BreakableItem", "Npc", "STP", "KiboArea", "WorkingPoint", "GuideNavigator",
                "FishingPoint"};
            std::string line = "hud-track probe: EWorldObjectType";
            for (const char* name : names) {
                const auto value = EnumValue(r, objectType, name);
                line += std::string(" ") + name + "=" +
                        (value ? std::to_string(*value) : std::string("missing"));
            }
            LogInfo(c, std::move(line));
        } else {
            LogWarning(c, "hud-track probe: EWorldObjectType class missing");
        }

        // 2. World managers.
        auto* worldClass = r.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
        auto* getMapMgr = ResolveMethod(r, worldClass, "get_MapMgr", 0);
        auto* getService = ResolveMethod(r, worldClass, "get_service", 0);
        auto* getCurWorldId = ResolveMethod(r, worldClass, "get_CurWorldId", 0);
        auto* getHudManager = ResolveMethod(r, worldClass, "get_SpecialMonsterHudManager", 0);
        Object* world{};
        const auto* getInstance = ResolveMethod(r, worldClass, "get_Instance", 0);
        if (getInstance) static_cast<void>(r.Invoke(getInstance, nullptr, nullptr, &world));
        Object* mapMgr{};
        if (getMapMgr && world) static_cast<void>(r.Invoke(getMapMgr, nullptr, nullptr, &mapMgr));
        Object* sceneService{};
        if (getService) static_cast<void>(r.Invoke(getService, nullptr, nullptr, &sceneService));
        Object* hudManager{};
        if (getHudManager) static_cast<void>(r.Invoke(getHudManager, nullptr, nullptr, &hudManager));
        std::int32_t scene{};
        if (getCurWorldId && world) {
            Object* result{};
            if (r.Invoke(getCurWorldId, world, nullptr, &result) && result)
                scene = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(result));
        }
        Object* mapStore{};
        if (mapMgr) {
            auto* managerClass = r.Functions().il2cpp_object_get_class(mapMgr);
            auto* getStore = ResolveMethod(r, managerClass, "GetMapStore", 0);
            if (!getStore) getStore = ResolveMethod(r, managerClass, "get_mapStore", 0);
            if (getStore) static_cast<void>(r.Invoke(getStore, mapMgr, nullptr, &mapStore));
        }
        Object* mapService{};
        if (sceneService) {
            auto* field = r.FindField(r.Functions().il2cpp_object_get_class(sceneService), "map");
            if (field) r.Functions().il2cpp_field_get_value(sceneService, field, &mapService);
        }
        LogInfo(c, "hud-track probe: managers scene=" + std::to_string(scene) + " mapMgr=" +
                       std::to_string(mapMgr != nullptr) + " mapStore=" +
                       std::to_string(mapStore != nullptr) + " mapService=" +
                       std::to_string(mapService != nullptr) + " hudManager=" +
                       std::to_string(hudManager != nullptr));

        // 3. MapStore tracking methods present in this build.
        if (mapStore) {
            auto* storeClass = r.Functions().il2cpp_object_get_class(mapStore);
            static constexpr std::array<std::pair<const char*, int>, 10> methods{
                std::pair{"SetNodeTargetTracingRaw", 11}, {"setNodeTargetTracingRaw", 11},
                {"SetNodeTargetTracing", 2}, {"SetExploreNodeTargetTracing", 2},
                {"GetExploreNodeTargetTracings", 0}, {"ClearNodeTargetTracing", 0},
                {"GetCurNodeTargetTracing", 0}, {"SetTrackKiboNode", 2}, {"GetTrackKiboNode", 0},
                {"TraceAreaDetectorType", 2}};
            std::string line = "hud-track probe: MapStore methods";
            for (const auto& [name, argc] : methods)
                line += std::string(" ") + name + "=" + (ResolveMethod(r, storeClass, name, argc) ? "y" : "n");
            LogInfo(c, std::move(line));

            // 4. Current trace state: explore list count and single-target info.
            auto* exploreField = r.FindField(storeClass, "exploreNodeTargetInfos");
            Object* exploreList{};
            if (exploreField)
                r.Functions().il2cpp_field_get_value(mapStore, exploreField, &exploreList);
            auto* curField = r.FindField(storeClass, "curTargetInfo");
            Object* curTarget{};
            if (curField) r.Functions().il2cpp_field_get_value(mapStore, curField, &curTarget);
            LogInfo(c, "hud-track probe: traces exploreCount=" + std::to_string(ListCount(r, exploreList)) +
                           " curTarget=" + std::to_string(curTarget != nullptr));
            if (curTarget) {
                LogInfo(c, "hud-track probe: curTarget sceneId=" +
                               std::to_string(static_cast<unsigned>(ReadIntField(r, curTarget, "sceneId"))) +
                               " nodeType=" + std::to_string(ReadIntField(r, curTarget, "nodeType")) +
                               " id=" + std::to_string(ReadIntField(r, curTarget, "id")) +
                               " worldMapId=" + std::to_string(ReadIntField(r, curTarget, "worldMapId")) +
                               " filterMarkId=" + std::to_string(ReadIntField(r, curTarget, "filterMarkId")) +
                               " param=" + std::to_string(ReadIntField(r, curTarget, "param")));
                LogInfo(c, "hud-track probe: curTarget icon='" + ReadStringField(r, curTarget, "icon") +
                               "' iconBg='" + ReadStringField(r, curTarget, "iconBg") +
                               "' name='" + ReadStringField(r, curTarget, "name") +
                               "' desc='" + ReadStringField(r, curTarget, "desc") + "'");
            }
            if (exploreList) {
                const auto* getItem = r.FindMethod(r.Functions().il2cpp_object_get_class(exploreList), "get_Item", 1);
                if (getItem) {
                    for (std::int32_t index = 0; index < 3; ++index) {
                        void* args[]{&index};
                        Object* entry{};
                        if (!r.Invoke(getItem, exploreList, args, &entry) || !entry) continue;
                        LogInfo(c, "hud-track probe: explore[" + std::to_string(index) + "] nodeType=" +
                                       std::to_string(ReadIntField(r, entry, "nodeType")) +
                                       " id=" + std::to_string(ReadIntField(r, entry, "id")) +
                                       " icon='" + ReadStringField(r, entry, "icon") + "'");
                    }
                }
            }
        } else {
            LogWarning(c, "hud-track probe: MapStore unavailable");
        }

        // 5. Static object counts per candidate type.
        if (mapService && scene) {
            auto* serviceClass = r.Functions().il2cpp_object_get_class(mapService);
            auto* getIds = ResolveMethod(r, serviceClass, "GetObjectsIdByType", 2);
            auto* objectType = ObjectTypeClass(r);
            if (objectType && getIds) {
                static constexpr std::array<const char*, 12> types{"Chest", "KiboEgg", "ChestWooden",
                    "ChestSilver", "ChestIron", "ChestGold", "PuzzleChestItem", "PuzzleItem", "Wumi",
                    "Oculus", "AffixBoss", "RandomEnemies"};
                std::string line = "hud-track probe: objects";
                for (const char* name : types) {
                    const auto value = EnumValue(r, objectType, name);
                    if (!value) continue;
                    std::int32_t type = *value;
                    void* args[]{&scene, &type};
                    Object* list{};
                    if (!r.Invoke(getIds, mapService, args, &list)) continue;
                    line += std::string(" ") + name + "=" + std::to_string(ListCount(r, list));
                }
                LogInfo(c, std::move(line));
            }
        }

        // 6. General world HUD: managers, default configs and TDWorldHud samples.
        auto* getHudMgr = ResolveMethod(r, worldClass, "get_HUDMgr", 0);
        auto* getScreenGuide = ResolveMethod(r, worldClass, "get_ScreenGuideMgr", 0);
        auto* getInteractHud = ResolveMethod(r, worldClass, "get_InteractHudMgr", 0);
        Object* worldHud{};
        if (getHudMgr) static_cast<void>(r.Invoke(getHudMgr, nullptr, nullptr, &worldHud));
        Object* screenGuide{};
        if (getScreenGuide) static_cast<void>(r.Invoke(getScreenGuide, nullptr, nullptr, &screenGuide));
        Object* interactHud{};
        if (getInteractHud) static_cast<void>(r.Invoke(getInteractHud, nullptr, nullptr, &interactHud));
        LogInfo(c, "hud-track probe: hud2 managers hudMgr=" + std::to_string(worldHud != nullptr) +
                       " screenGuide=" + std::to_string(screenGuide != nullptr) +
                       " interactHud=" + std::to_string(interactHud != nullptr));
        auto* hudDefine = r.FindClassAnyImage("Lens.Gameplay.Modules.Azur.WorldHud", "WorldHudDefine");
        auto* getDefaultConfig = ResolveMethod(r, hudDefine, "GetHudTypeDefaultConfig", 2);
        auto* hudTypeClass =
            r.FindClassAnyImage("Lens.Gameplay.Modules.Azur.WorldHud", "WorldHudDefine.EWorldHudType");
        if (getDefaultConfig && hudTypeClass) {
            std::string line = "hud-track probe: defaultHudConfig";
            for (const char* name : {"CommonImage", "SingleImage", "Special", "NameBar"}) {
                const auto value = EnumValue(r, hudTypeClass, name);
                if (!value) continue;
                std::int32_t type = *value;
                std::int32_t configId = -1;
                void* args[]{&type, &configId};
                Object* ok{};
                if (r.Invoke(getDefaultConfig, nullptr, args, &ok) && ok &&
                    *static_cast<const bool*>(r.Functions().il2cpp_object_unbox(ok)))
                    line += std::string(" ") + name + "=" + std::to_string(configId);
                else
                    line += std::string(" ") + name + "=none";
            }
            LogInfo(c, std::move(line));
        }
        if (worldHud) {
            auto* hudClass = r.Functions().il2cpp_object_get_class(worldHud);
            auto* getConfig = ResolveMethod(r, hudClass, "GetHudConfig", 1);
            if (getConfig) {
                std::string line;
                std::int32_t found{};
                for (std::int32_t id = 1; id <= 200 && found < 40; ++id) {
                    void* args[]{&id};
                    Object* boxed{};
                    if (!r.Invoke(getConfig, worldHud, args, &boxed) || !boxed) continue;
                    const auto* unboxed = static_cast<const std::uint8_t*>(r.Functions().il2cpp_object_unbox(boxed));
                    if (!unboxed) continue;
                    // TDWorldHud rowOffset 0x10; get_id/get_hudType/get_imagePath via methods.
                    auto* rowClass = r.Functions().il2cpp_object_get_class(boxed);
                    auto* rowData = static_cast<Object*>(r.Functions().il2cpp_object_unbox(boxed));
                    auto* getId = ResolveMethod(r, rowClass, "get_id", 0);
                    if (!getId) continue;
                    Object* idValue{};
                    if (!r.Invoke(getId, boxed, nullptr, &idValue) || !idValue) continue;
                    if (*static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(idValue)) != id)
                        continue;
                    ++found;
                    auto* getHudType = ResolveMethod(r, rowClass, "get_hudType", 0);
                    auto* getImagePath = ResolveMethod(r, rowClass, "get_imagePath", 0);
                    auto* getResource = ResolveMethod(r, rowClass, "get_resource", 0);
                    std::int32_t hudType{};
                    if (getHudType) {
                        Object* value{};
                        if (r.Invoke(getHudType, rowData, nullptr, &value) && value)
                            hudType = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(value));
                    }
                    std::string imagePath;
                    if (getImagePath) {
                        Object* value{};
                        if (r.Invoke(getImagePath, rowData, nullptr, &value) && value)
                            imagePath = r.ReadString(value).value_or(std::string{});
                    }
                    std::string resource;
                    if (getResource) {
                        Object* value{};
                        if (r.Invoke(getResource, rowData, nullptr, &value) && value)
                            resource = r.ReadString(value).value_or(std::string{});
                    }
                    line += " [" + std::to_string(id) + " t" + std::to_string(hudType) + " img'" +
                            imagePath + "' res'" + resource + "']";
                }
                if (!line.empty()) LogInfo(c, "hud-track probe: TDWorldHud" + std::move(line));
            }
        }

        // 7. Real map node examples: icon paths and node ids for building trace infos.
        if (mapMgr) {
            auto* managerClass = r.Functions().il2cpp_object_get_class(mapMgr);
            auto* getCollections = ResolveMethod(r, managerClass, "GetAllCollectionNode", 2);
            if (getCollections) {
                bool includeHidden = true;
                void* args[]{&scene, &includeHidden};
                Object* list{};
                if (r.Invoke(getCollections, mapMgr, args, &list) && list) {
                    const auto count = ListCount(r, list);
                    const auto* getItem =
                        r.FindMethod(r.Functions().il2cpp_object_get_class(list), "get_Item", 1);
                    LogInfo(c, "hud-track probe: collectionNodes count=" + std::to_string(count));
                    if (getItem) {
                        for (std::int32_t index = 0; index < count && index < 3; ++index) {
                            void* itemArgs[]{&index};
                            Object* node{};
                            if (!r.Invoke(getItem, list, itemArgs, &node) || !node) continue;
                            LogInfo(c, "hud-track probe: node[" + std::to_string(index) + "] type=" +
                                           std::to_string(ReadIntField(r, node, "type")) +
                                           " id=" + std::to_string(ReadIntField(r, node, "id")) +
                                           " worldMapId=" + std::to_string(ReadIntField(r, node, "worldMapId")) +
                                           " sceneId=" + std::to_string(ReadIntField(r, node, "sceneId")) +
                                           " param=" + std::to_string(ReadIntField(r, node, "param")));
                            LogInfo(c, "hud-track probe: node[" + std::to_string(index) + "] icon='" +
                                           ReadStringField(r, node, "iconPath") + "' iconBg='" +
                                           ReadStringField(r, node, "iconBg") + "' name='" +
                                           ReadStringField(r, node, "name") + "'");
                        }
                    }
                }
            }
        }

        // 8. Event dispatch: methods on MapStore that raise EMapStoreEvent.
        if (mapStore) {
            auto* storeClass = r.Functions().il2cpp_object_get_class(mapStore);
            std::string line = "hud-track probe: MapStore dispatch";
            void* iterator{};
            const auto& api = r.Functions();
            while (const auto* method = api.il2cpp_class_get_methods(storeClass, &iterator)) {
                const char* name = api.il2cpp_method_get_name(method);
                if (!name) continue;
                const std::string value(name);
                if (value.find("Event") == std::string::npos &&
                    value.find("Dispatch") == std::string::npos &&
                    value.find("Notify") == std::string::npos &&
                    value.find("Refresh") == std::string::npos)
                    continue;
                if (line.size() > 900) break;
                line += " " + value + "/" +
                        std::to_string(api.il2cpp_method_get_param_count(method));
            }
            LogInfo(c, std::move(line));
        }

        // 9b. Node type -> mapSievingType mapping and the sieving enum values.
        if (auto* sievingClass = r.FindClassAnyImage("Azur.Gameplay.MapManager", "mapSievingType")) {
            std::string line = "hud-track probe: mapSievingType";
            for (const char* name : {"none", "all", "transfer", "npc", "wood", "ore", "stone", "collection",
                     "dungeon", "boss", "dynamicDungeon", "selfNode", "fish", "dungeonBoss", "kiboDuel",
                     "kiboHabitat", "challenge", "explore", "wumi", "eliteBoss", "monsterBoss", "oculus",
                     "task", "target", "mythicalPet", "homeTrace", "specialPet", "mapCollectionItem",
                     "manyKiboAppear", "kiboEgg"}) {
                const auto value = EnumValue(r, sievingClass, name);
                line += std::string(" ") + name + "=" + (value ? std::to_string(*value) : std::string("?"));
            }
            LogInfo(c, std::move(line));
        } else {
            LogInfo(c, "hud-track probe: mapSievingType class missing");
        }
        // MapKiboEggNode / MapNode type ids: the NodeType a kibo egg map node carries.
        for (const auto& [className, ns] : std::array<std::pair<const char*, const char*>, 5>{{
                 {"MapKiboEggNode", "Lens.Gameplay.UI"}, {"MapNode", "Lens.Gameplay.UI"},
                 {"MapSpecialPetNode", "Lens.Gameplay.UI"}, {"MapWumiNode", "Lens.Gameplay.UI"},
                 {"MapOculusNode", "Lens.Gameplay.UI"}}}) {
            auto* nodeClass = r.FindClassAnyImage(ns, className);
            if (!nodeClass) {
                LogInfo(c, std::string("hud-track probe: node class missing ") + className);
                continue;
            }
            auto* object = api2.il2cpp_object_new(nodeClass);
            if (!object) continue;
            auto* ctor = r.FindMethod(nodeClass, ".ctor", 0);
            Object* ignored{};
            std::int32_t typeValue{-999};
            if (ctor && r.Invoke(ctor, object, nullptr, &ignored)) {
                auto* getType = ResolveMethod(r, nodeClass, "GetType", 0);
                Object* boxed{};
                if (getType && r.Invoke(getType, object, nullptr, &boxed) && boxed)
                    typeValue = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(boxed));
            }
            LogInfo(c, std::string("hud-track probe: ") + className + ".GetType()=" +
                            std::to_string(typeValue) + " field.type=" +
                            std::to_string(ReadIntField(r, object, "type")));
        }
        if (auto* itemClass = r.FindClassAnyImage("Lens.Gameplay.UI", "MapGuideNodeItem")) {
            std::string line = "hud-track probe: MapGuideNodeItem consts";
            for (const char* name : {"SpecialKiboFilterMarkId", "SpecialPetNodeFilterMarkId", "KiboEggFilterMarkId"}) {
                const auto value = EnumValue(r, itemClass, name);
                line += std::string(" ") + name + "=" + (value ? std::to_string(*value) : std::string("missing"));
            }
            LogInfo(c, std::move(line));
        }
        if (mapStore) {
            auto* storeClass = r.FindClassAnyImage("Lens.Gameplay.UI", "MapStore");
            std::string line = "hud-track probe: MapStore consts";
            for (const char* name : {"BattleExplorePetEggFilterMarkId", "BattleExploreSpecialKiboFilterMarkId",
                     "BattleExploreSearchTypeAll", "BattleExploreSearchTypePetEgg", "BattleExploreSearchTypeSpecialKibo"}) {
                const auto value = EnumValue(r, storeClass, name);
                line += std::string(" ") + name + "=" + (value ? std::to_string(*value) : std::string("missing"));
            }
            LogInfo(c, std::move(line));
        }

        // 9. Tracking icon constants on ModuleScreenGuide (static literal strings).
        if (auto* guideModule = r.FindClassAnyImage("Lens.Gameplay.UI", "ModuleScreenGuide")) {
            std::string line = "hud-track probe: guideIcons";
            for (const char* name : {"SPECIAL_KIBO_TRACK_ICON", "MASCOT_TRACK_ICON"}) {
                auto* field = r.FindField(guideModule, name);
                if (!field || !(r.Functions().il2cpp_field_get_flags(field) & 0x10U)) {
                    line += std::string(" ") + name + "=missing";
                    continue;
                }
                Object* value{};
                r.Functions().il2cpp_field_static_get_value(field, &value);
                line += std::string(" ") + name + "='" +
                        r.ReadString(value).value_or(std::string{"?"}) + "'";
            }
            LogInfo(c, std::move(line));
        }

        // 10. TDWorldFilterMark rows: per-category icons for later tracking categories.
        // 9c. Real map nodes per sieving type: the authoritative NodeTargetInfo samples.
        if (mapMgr) {
            auto* managerClass = r.Functions().il2cpp_object_get_class(mapMgr);
            auto* getByType = ResolveMethod(r, managerClass, "GetMapNodeListByType", 3);
            if (getByType) {
                for (const auto& [label, sieving] : std::array<std::pair<const char*, int>, 6>{{
                         {"kiboEgg", 91}, {"wumi", 25}, {"oculus", 90}, {"specialPet", 99},
                         {"collection", 9}, {"explore", 23}}}) {
                    std::int32_t sceneArg = static_cast<std::int32_t>(scene);
                    std::int32_t typeArg = sieving;
                    bool includeHidden = true;
                    void* args[]{&sceneArg, &typeArg, &includeHidden};
                    Object* list{};
                    if (!r.Invoke(getByType, mapMgr, args, &list) || !list) {
                        LogInfo(c, std::string("hud-track probe: nodes ") + label + " list=null");
                        continue;
                    }
                    const auto count = ListCount(r, list);
                    std::string line = std::string("hud-track probe: nodes ") + label +
                                       " count=" + std::to_string(count);
                    const auto* getItem = r.FindMethod(r.Functions().il2cpp_object_get_class(list), "get_Item", 1);
                    for (std::int32_t index = 0; getItem && index < count && index < 3; ++index) {
                        void* itemArgs[]{&index};
                        Object* node{};
                        if (!r.Invoke(getItem, list, itemArgs, &node) || !node) continue;
                        line += " {class=" + std::string(api2.il2cpp_class_get_name(
                                     r.Functions().il2cpp_object_get_class(node))) +
                                " type=" + std::to_string(ReadIntField(r, node, "type")) +
                                " id=" + std::to_string(ReadIntField(r, node, "id")) +
                                " filterMarkId=" + std::to_string(ReadIntField(r, node, "filterMarkId")) +
                                " param=" + std::to_string(ReadIntField(r, node, "param")) +
                                " icon='" + ReadStringField(r, node, "iconPath") + "' iconBg='" +
                                ReadStringField(r, node, "iconBg") + "'}";
                    }
                    LogInfo(c, std::move(line));
                }
            }
        }
        if (auto* markTableClass = r.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldFilterMarkTable")) {
            std::int32_t sceneArg = static_cast<std::int32_t>(scene);
            void* listArgs[]{&sceneArg};
            auto* getList = ResolveMethod(r, markTableClass, "GetListDataBySceneId", 1);
            Object* list{};
            if (getList && r.Invoke(getList, nullptr, listArgs, &list) && list) {
                const auto count = ListCount(r, list);
                const auto* getItem = r.FindMethod(r.Functions().il2cpp_object_get_class(list), "get_Item", 1);
                std::string line;
                for (std::int32_t index = 0; getItem && index < count; ++index) {
                    void* itemArgs[]{&index};
                    Object* row{};
                    if (!r.Invoke(getItem, list, itemArgs, &row) || !row) continue;
                    auto* rowClass = r.Functions().il2cpp_object_get_class(row);
                    // Value-type rows: invoke their methods on the unboxed data pointer.
                    auto* rowData = static_cast<Object*>(r.Functions().il2cpp_object_unbox(row));
                    std::int32_t id{-1}, markType{-1}, trackType{-1};
                    if (auto* getId = ResolveMethod(r, rowClass, "get_id", 0)) {
                        Object* value{};
                        if (r.Invoke(getId, rowData, nullptr, &value) && value)
                            id = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(value));
                    }
                    if (auto* getMarkType = ResolveMethod(r, rowClass, "get_markType", 0)) {
                        Object* value{};
                        if (r.Invoke(getMarkType, rowData, nullptr, &value) && value)
                            markType = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(value));
                    }
                    if (auto* getTrackType = ResolveMethod(r, rowClass, "get_trackType", 0)) {
                        Object* value{};
                        if (r.Invoke(getTrackType, rowData, nullptr, &value) && value)
                            trackType = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(value));
                    }
                    std::string icon0;
                    if (auto* getIcon = ResolveMethod(r, rowClass, "get_icon", 0)) {
                        Object* value{};
                        if (r.Invoke(getIcon, rowData, nullptr, &value) && value) {
                            Object* element{};
                            if (r.ArrayReferenceAt(value, 0, &element) && element)
                                icon0 = r.ReadString(element).value_or("");
                        }
                    }
                    line += " [" + std::to_string(id) + " m" + std::to_string(markType) + " t" +
                            std::to_string(trackType) + " '" + icon0 + "']";
                    if (line.size() > 1400) {
                        LogInfo(c, "hud-track probe: filterMarks" + std::move(line));
                        line.clear();
                    }
                }
                if (!line.empty()) LogInfo(c, "hud-track probe: filterMarks" + std::move(line));
            }
        }
    } catch (...) {
        detail = "exception";
    }
    if (!detail.empty()) LogWarning(c, "hud-track probe: runtime probe failed " + detail);
}

CabbirdStatusV1 CABBIRD_CALL RuntimeProbeThunk(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    if (!api || api->struct_size < sizeof(*api) || api->api_version != 2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    auto& c = *static_cast<Context*>(user);
    const Runtime runtime(api->v1);
    RuntimeProbe(c, runtime, *api);
    return Ok();
}

// --- probe: dump queue (Render queues, Game tick polls) ----------------------

void TickDumpQueue(Context& c) {
    std::scoped_lock lock(c.settingsMutex);
    if (!c.dump || c.dumpIndex >= DumpFilterCount()) return;
    if (c.dumpRequested) {
        CabbirdDumpResultV1 result{sizeof(result)};
        if (!Succeeded(c.dump->state(c.dump->user, &result))) return;
        if (result.state == CABBIRD_DUMP_V1_RESULT_PENDING) return;
        const auto name = DumpFilter(c.dumpIndex);
        LogInfo(c, std::string("hud-track probe: dump ") + name + " state=" +
                       std::to_string(result.state) + " bytes=" + std::to_string(result.bytes_written) +
                       " classes=" + std::to_string(result.class_count) + " faults=" +
                       std::to_string(result.contained_faults));
        c.dumpRequested = false;
        ++c.dumpIndex;
        if (c.dumpIndex >= DumpFilterCount()) LogInfo(c, "hud-track probe: dumps done");
        return;
    }
    const std::string name = DumpFilter(c.dumpIndex);
    std::error_code error;
    const auto path = (c.probeDirectory / ("probe_" + name + ".txt")).wstring();
    if (path.empty()) return;
    CabbirdDumpRequestV1 request{sizeof(request)};
    request.flags = CABBIRD_DUMP_V1_FIELDS | CABBIRD_DUMP_V1_METHODS;
    request.image_filter = nullptr;
    request.image_filter_size = 0;
    request.class_filter = name.c_str();
    request.class_filter_size = static_cast<std::uint32_t>(name.size());
    request.output_path = path.c_str();
    request.output_path_length = static_cast<std::uint32_t>(path.size());
    CabbirdDumpResultV1 result{sizeof(result)};
    const auto status = c.dump->run(c.dump->user, &request, &result);
    if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_CONFLICT) {
        LogWarning(c, "hud-track probe: dump " + name + " rejected code=" + std::to_string(status.code));
        ++c.dumpIndex;
        return;
    }
    c.dumpRequested = true;
}

// --- settings UI --------------------------------------------------------------

// Native tracking via the game's own public MapStore API. 0.2.0 abandons the
// hand-built NodeTargetInfo + UpsertExploreNodeTarget path (that RVA is a shared
// stub, so the "success" was a no-op and the icon never resolved). Instead every
// category calls MapStore.SetNodeTargetTracingRaw(sceneId, nodeType, id, pos, icon,
// iconBg, name, desc, worldMapId, filterMarkId, param): the game builds the
// NodeTargetInfo itself, resolves the category icon through its own tables and
// dispatches the refresh event. nodeType is a MapManager.mapSievingType value.
struct TrackRuntime {
    bool bound{};
    std::uint32_t scene{};
    CabbirdIl2CppGCHandleV1 store{};
    CabbirdIl2CppGCHandleV1 mapService{};
    CabbirdIl2CppGCHandleV1 worldMap{};
    const Method* setRaw{};
    const Method* cancelExplore{};
    const Method* isExploreTracing{};
    const Method* getIds{};
    const Method* getPos{};
    std::int32_t eggFilterMarkId{-1};
    std::vector<std::int32_t> activeIds;
    std::chrono::steady_clock::time_point nextTick{};
};

void FreeTrackHandles(const Runtime& r, TrackRuntime& t);

// mapSievingType values read at runtime (0.1.1 probe): the nodeType space.
constexpr std::int32_t kSievingKiboEgg = 91;
constexpr std::size_t kMaxTargetsPerCategory = 16;
constexpr const char* kEggName = "Kibo Egg";
constexpr const char* kEggIcon = "UI/Icon/MapNode/tex_icon_mapnode_specialqibo.png";

Object* InvokeStatic(const Runtime& r, CabbirdIl2CppClassV1* cls, const char* name, int argc) {
    const auto* method = ResolveMethod(r, cls, name, argc);
    Object* result{};
    if (method) static_cast<void>(r.Invoke(method, nullptr, nullptr, &result));
    return result;
}

Object* UnboxInt(const Runtime& r, Object* boxed, std::int32_t& out) {
    if (boxed) out = *static_cast<const std::int32_t*>(r.Functions().il2cpp_object_unbox(boxed));
    return boxed;
}

bool BindTrack(Context& c, const Runtime& r, TrackRuntime& t) {
    auto& api = r.Functions();
    auto* worldClass = r.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    if (!worldClass) return false;
    Object* world = InvokeStatic(r, worldClass, "get_Instance", 0);
    if (!world) return false;
    std::int32_t scene{};
    {
        const auto* get = ResolveMethod(r, worldClass, "get_CurWorldId", 0);
        Object* value{};
        if (!get || !r.Invoke(get, world, nullptr, &value) || !value) return false;
        UnboxInt(r, value, scene);
    }
    if (scene <= 0) return false;
    Object* mapMgr = InvokeStatic(r, worldClass, "get_MapMgr", 0);
    if (!mapMgr) return false;
    Object* store{};
    {
        auto* cls = api.il2cpp_object_get_class(mapMgr);
        const auto* get = ResolveMethod(r, cls, "GetMapStore", 0);
        if (!get) get = ResolveMethod(r, cls, "get_mapStore", 0);
        if (!get || !r.Invoke(get, mapMgr, nullptr, &store) || !store) return false;
    }
    Object* mapService{};
    {
        Object* service = InvokeStatic(r, worldClass, "get_service", 0);
        if (service) {
            if (auto* f = r.FindField(api.il2cpp_object_get_class(service), "map"))
                api.il2cpp_field_get_value(service, f, &mapService);
        }
    }
    Object* worldMap = InvokeStatic(r, worldClass, "get_WorldMapMgr", 0);
    if (!mapService || !worldMap) return false;

    FreeTrackHandles(r, t);
    t.scene = static_cast<std::uint32_t>(scene);
    t.store = api.il2cpp_gchandle_new(store, false);
    t.mapService = api.il2cpp_gchandle_new(mapService, false);
    t.worldMap = api.il2cpp_gchandle_new(worldMap, false);
    auto* storeClass = api.il2cpp_object_get_class(store);
    t.setRaw = ResolveMethod(r, storeClass, "SetNodeTargetTracingRaw", 11);
    t.cancelExplore = ResolveMethod(r, storeClass, "CancelExploreNodeTargetTracing", 2);
    t.isExploreTracing = ResolveMethod(r, storeClass, "IsExploreNodeTargetTracing", 2);
    t.getIds = ResolveMethod(r, api.il2cpp_object_get_class(mapService), "GetObjectsIdByType", 2);
    t.getPos = ResolveMethod(r, api.il2cpp_object_get_class(worldMap), "GetWorldMapCreatePos", 2);
    if (!t.setRaw || !t.cancelExplore || !t.getIds || !t.getPos) {
        LogInfo(c, "hud-track track: SetNodeTargetTracingRaw binding missing");
        return false;
    }
    if (auto* storeStatic = r.FindClassAnyImage("Lens.Gameplay.UI", "MapStore"))
        if (const auto id = EnumValue(r, storeStatic, "BattleExplorePetEggFilterMarkId")) t.eggFilterMarkId = *id;
    t.bound = true;
    LogInfo(c, "hud-track track: bound scene=" + std::to_string(t.scene) +
                   " raw=1 eggMark=" + std::to_string(t.eggFilterMarkId));
    return true;
}

void UntrackAll(const Runtime& r, TrackRuntime& t) {
    auto& api = r.Functions();
    auto* store = api.il2cpp_gchandle_get_target(t.store);
    if (!store || !t.cancelExplore) {
        t.activeIds.clear();
        return;
    }
    for (const auto id : t.activeIds) {
        std::int32_t type = kSievingKiboEgg;
        std::int32_t targetId = id;
        void* args[]{&type, &targetId};
        Object* result{};
        static_cast<void>(r.Invoke(t.cancelExplore, store, args, &result));
    }
    t.activeIds.clear();
}

void FreeTrackHandles(const Runtime& r, TrackRuntime& t) {
    auto& api = r.Functions();
    if (t.store) api.il2cpp_gchandle_free(t.store);
    if (t.mapService) api.il2cpp_gchandle_free(t.mapService);
    if (t.worldMap) api.il2cpp_gchandle_free(t.worldMap);
    t.store = t.mapService = t.worldMap = {};
}

// One category entry through the game's public raw setter. The game resolves the
// icon from (nodeType, filterMarkId) via TDWorldFilterMark; icon is a fallback.
bool TraceOne(const Runtime& r, TrackRuntime& t, std::int32_t nodeType, std::int32_t id,
              const float position[3], const char* icon, const char* iconBg, const char* name,
              std::int32_t filterMarkId) {
    auto& api = r.Functions();
    auto* store = api.il2cpp_gchandle_get_target(t.store);
    if (!store) return false;
    std::uint32_t sceneId = t.scene;
    std::int32_t type = nodeType;
    std::int32_t targetId = id;
    float pos[3]{position[0], position[1], position[2]};
    std::int32_t worldMapId = 0;
    std::int32_t markId = filterMarkId;
    std::int32_t param = 0;
    Object* iconObj = api.il2cpp_string_new(icon ? icon : "");
    Object* iconBgObj = api.il2cpp_string_new(iconBg ? iconBg : "");
    Object* nameObj = api.il2cpp_string_new(name ? name : "");
    Object* descObj = api.il2cpp_string_new("");
    void* args[]{&sceneId, &type, &targetId, pos, &iconObj, &iconBgObj, &nameObj, &descObj,
                 &worldMapId, &markId, &param};
    Object* result{};
    return r.Invoke(t.setRaw, store, args, &result);
}

std::vector<std::int32_t> CollectIds(const Runtime& r, TrackRuntime& t, std::int32_t objectType) {
    auto& api = r.Functions();
    std::vector<std::int32_t> ids;
    auto* mapService = api.il2cpp_gchandle_get_target(t.mapService);
    if (!mapService) return ids;
    std::int32_t sceneArg = static_cast<std::int32_t>(t.scene);
    std::int32_t typeArg = objectType;
    void* args[]{&sceneArg, &typeArg};
    Object* list{};
    if (!r.Invoke(t.getIds, mapService, args, &list) || !list) return ids;
    const auto count = ListCount(r, list);
    const auto* getItem = r.FindMethod(api.il2cpp_object_get_class(list), "get_Item", 1);
    for (std::int32_t index = 0; getItem && index < count && ids.size() < kMaxTargetsPerCategory; ++index) {
        void* itemArgs[]{&index};
        Object* boxed{};
        if (!r.Invoke(getItem, list, itemArgs, &boxed) || !boxed) continue;
        ids.push_back(*static_cast<const std::int32_t*>(api.il2cpp_object_unbox(boxed)));
    }
    return ids;
}

bool ObjectPosition(const Runtime& r, TrackRuntime& t, std::int32_t id, float out[3]) {
    auto& api = r.Functions();
    auto* worldMap = api.il2cpp_gchandle_get_target(t.worldMap);
    if (!worldMap) return false;
    std::int32_t targetId = id;
    void* args[]{&targetId, out};
    Object* ok{};
    return r.Invoke(t.getPos, worldMap, args, &ok) && ok &&
           *static_cast<const bool*>(api.il2cpp_object_unbox(ok));
}

void TickTrack(Context& c, const Runtime& r, TrackRuntime& t, const Settings& settings,
               std::chrono::steady_clock::time_point now) {
    if (!settings.kiboEgg) {
        if (t.bound && !t.activeIds.empty()) {
            UntrackAll(r, t);
            LogInfo(c, "hud-track track: tracking off, cleared");
        }
        return;
    }
    if (now < t.nextTick) return;
    t.nextTick = now + std::chrono::milliseconds(2000);
    if (!t.bound && !BindTrack(c, r, t)) return;

    // Scene change invalidates the entries.
    auto* worldClass = r.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    std::int32_t scene{};
    if (Object* world = InvokeStatic(r, worldClass, "get_Instance", 0)) {
        const auto* get = ResolveMethod(r, worldClass, "get_CurWorldId", 0);
        Object* value{};
        if (get && r.Invoke(get, world, nullptr, &value)) UnboxInt(r, value, scene);
    }
    if (scene <= 0 || static_cast<std::uint32_t>(scene) != t.scene) {
        UntrackAll(r, t);
        t.bound = false;
        return;
    }
    auto* eggType = ObjectTypeClass(r);
    const auto eggObjectType = eggType ? EnumValue(r, eggType, "KiboEgg") : std::nullopt;
    if (!eggObjectType) return;
    const auto wanted = CollectIds(r, t, *eggObjectType);
    std::int32_t added{}, removed{};
    for (const auto id : t.activeIds) {
        if (std::find(wanted.begin(), wanted.end(), id) != wanted.end()) continue;
        auto& api = r.Functions();
        auto* store = api.il2cpp_gchandle_get_target(t.store);
        std::int32_t type = kSievingKiboEgg;
        std::int32_t targetId = id;
        void* args[]{&type, &targetId};
        Object* result{};
        if (store && r.Invoke(t.cancelExplore, store, args, &result)) ++removed;
    }
    t.activeIds.erase(std::remove_if(t.activeIds.begin(), t.activeIds.end(), [&](std::int32_t id) {
        return std::find(wanted.begin(), wanted.end(), id) == wanted.end();
    }), t.activeIds.end());
    for (const auto id : wanted) {
        if (std::find(t.activeIds.begin(), t.activeIds.end(), id) != t.activeIds.end()) continue;
        float position[3]{};
        if (!ObjectPosition(r, t, id, position)) continue;
        if (TraceOne(r, t, kSievingKiboEgg, id, position, kEggIcon, "", kEggName, t.eggFilterMarkId)) {
            t.activeIds.push_back(id);
            ++added;
        } else {
            LogWarning(c, "hud-track track: SetNodeTargetTracingRaw failed id=" + std::to_string(id));
            break;
        }
    }
    if (added || removed)
        LogInfo(c, "hud-track track: eggs wanted=" + std::to_string(wanted.size()) +
                       " added=" + std::to_string(added) + " removed=" + std::to_string(removed));
}

struct TrackFrame {
    Context* context;
    Settings settings;
    std::chrono::steady_clock::time_point now;
};

CabbirdStatusV1 CABBIRD_CALL TrackTickThunk(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    auto* frame = static_cast<TrackFrame*>(user);
    const Runtime runtime(api->v1);
    if (frame->context->track)
        TickTrack(*frame->context, runtime, *frame->context->track, frame->settings, frame->now);
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL TrackStopCleanup(void* user) noexcept;
void DrawToggles(Context& c, Settings& target, std::initializer_list<const FieldRef*> fields) {
    for (const auto* field : fields) {
        const auto label = c.text.Label(field->key, field->english, field->name);
        c.ui->checkbox(c.ui->user, StringView(label), &(target.*field->member));
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>();
        c->text = Localizer(host);
        const Host services(host);
        c->core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        c->ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        c->windows = services.Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->scheduler =
            services.Query<CabbirdSchedulerServiceV1>(CABBIRD_SCHEDULER_SERVICE_V1_ID, 1).get();
        c->il2cpp = services.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V1_ID, 2).get();
        c->dump = services.Query<CabbirdUnityDumpServiceV1>(CABBIRD_UNITY_DUMP_SERVICE_V1_ID, 1).get();
        c->lifecycle =
            services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID, 1).get();
        if (!c->core || !c->core->log || !c->ui || !c->ui->checkbox || !c->ui->begin_tab_bar ||
            !c->ui->begin_tab_item || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->scheduler ||
            !c->scheduler->schedule)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!c->config.Bind(host, kSchemaId, Schema())) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        // Probe output lives outside the watched plugin directory: files written
        // inside it re-trigger package reloads (0.0.1 reload loop).
        c->probeDirectory = std::filesystem::path("C:\\hud-track-probe");
        std::error_code error;
        std::filesystem::create_directories(c->probeDirectory, error);
        c->track = std::make_unique<TrackRuntime>();
        if (c->lifecycle && c->lifecycle->register_stop_cleanup) {
            const auto status = c->lifecycle->register_stop_cleanup(
                c->lifecycle->user, TrackStopCleanup, c.get(), &c->cleanup);
            if (!Succeeded(status)) c->cleanup = {};
        }
        if (const auto saved = c->config.Read()) {
            try {
                Settings loaded;
                loaded.probe = saved->value("probe", loaded.probe);
                for (const auto& field : kFields)
                    loaded.*field.member = saved->value(field.name, loaded.*field.member);
                if (Valid(loaded)) c->settings = loaded;
                else LogWarning(*c, c->text.Text("log.settings-invalid",
                    "Visual Range Tracker: saved settings are invalid; defaults retained."));
            } catch (...) {
                LogWarning(*c, c->text.Text("log.settings-invalid",
                    "Visual Range Tracker: saved settings are invalid; defaults retained."));
            }
        }
        *output = c.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL TrackCleanupThunk(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    auto& c = *static_cast<Context*>(user);
    if (c.track) {
        const Runtime runtime(api->v1);
        UntrackAll(runtime, *c.track);
        FreeTrackHandles(runtime, *c.track);
        c.track->bound = false;
    }
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL TrackStopCleanup(void* user) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!c.il2cpp || !c.track) return Ok();
    return c.il2cpp->with_runtime_v2(c.il2cpp->user, TrackCleanupThunk, &c);
}

CabbirdStatusV1 CABBIRD_CALL Start(void* user) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        const auto title = c.text.Text("window.title", "Visual Range Tracker");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("hud-track.main");
        spec.title = StringView(title);
        spec.initial_width = 360;
        spec.initial_height = 460;
        spec.minimum_width = 280;
        spec.minimum_height = 220;
        spec.default_open = 1;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* user, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        c.running.store(false);
        bool released = true;
        if (c.cleanup.id && c.lifecycle) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            released = (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND);
            c.cleanup = {};
        }
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            released = (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND);
            c.window = {};
        }
        return released ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* user) noexcept {
    try {
        delete static_cast<Context*>(user);
    } catch (...) {}
}

void CABBIRD_CALL Update(void* user, double) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        // Settings flush (config writes are not allowed in Render).
        Json document;
        {
            std::scoped_lock lock(c.settingsMutex);
            if (c.pendingSave) {
                document = std::move(c.pendingDocument);
                c.pendingSave = false;
            }
        }
        if (!document.empty() && !c.config.Write(document))
            LogWarning(c, c.text.Text("log.save-failed",
                "Visual Range Tracker: settings could not be written."));
    } catch (...) {}
    try {
        // Probe module: dump queue polling + one-shot runtime probe.
        if (c.settings.probe) {
            TickDumpQueue(c);
            if (!c.runtimeProbed && c.il2cpp && !c.dumpRequested) {
                c.runtimeProbed = true;
                const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, RuntimeProbeThunk, &c);
                if (!Succeeded(status)) LogWarning(c, "hud-track probe: with_runtime unavailable code=" +
                                                           std::to_string(status.code));
            }
        }
        // Multi-target tracking tick (Game domain, 2 s cadence inside TickTrack).
        if (c.il2cpp && c.track) {
            Settings snapshot;
            {
                std::scoped_lock lock(c.settingsMutex);
                snapshot = c.settings;
            }
            TrackFrame frame{&c, snapshot, std::chrono::steady_clock::now()};
            static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, TrackTickThunk, &frame));
        }
    } catch (...) {}
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        // Queue the next shape dump while the settings window may be closed.
        if (c.settings.probe && c.dump) {
            bool request{};
            {
                std::scoped_lock lock(c.settingsMutex);
                request = !c.dumpRequested && c.dumpIndex < DumpFilterCount();
            }
            if (request) TickDumpQueue(c);
        }

        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open)
            return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct EndWindow {
            Context& context;
            ~EndWindow() { static_cast<void>(context.windows->end(context.windows->user, context.window)); }
        } end{c};
        if (!visible) return;

        Settings before;
        {
            std::scoped_lock lock(c.settingsMutex);
            before = c.settings;
        }
        Settings current = before;

        if (c.ui->begin_tab_bar(c.ui->user, StringView("###hud-track.tabs"), 0)) {
            const auto common = c.text.Text("tab.common", "Common");
            if (c.ui->begin_tab_item(c.ui->user, StringView(common), nullptr, 0, 1)) {
                DrawToggles(c, current, {&kFields[0], &kFields[1], &kFields[2]});
                c.ui->end_tab_item(c.ui->user);
            }
            const auto specific = c.text.Text("tab.specific", "Specific");
            if (c.ui->begin_tab_item(c.ui->user, StringView(specific), nullptr, 0, 1)) {
                DrawToggles(c, current, {&kFields[3], &kFields[4], &kFields[5], &kFields[6],
                    &kFields[7], &kFields[8], &kFields[9], &kFields[10], &kFields[11], &kFields[12],
                    &kFields[13]});
                c.ui->end_tab_item(c.ui->user);
            }
            c.ui->end_tab_bar(c.ui->user);
        }

        if (!(current == before)) {
            std::scoped_lock lock(c.settingsMutex);
            c.settings = current;
            c.pendingDocument = Serialize(current);
            c.pendingSave = true;
        }
    } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    descriptor->id = StringView("yandifei.hud-track");
    descriptor->name = StringView("Visual Range Tracker");
    descriptor->author = StringView("yandifei");
    descriptor->version = StringView("0.2.0");
    descriptor->on_load = Load;
    descriptor->on_start = Start;
    descriptor->on_stop = Stop;
    descriptor->on_unload = Unload;
    descriptor->on_update = Update;
    descriptor->on_draw = Draw;
    return Ok();
}
