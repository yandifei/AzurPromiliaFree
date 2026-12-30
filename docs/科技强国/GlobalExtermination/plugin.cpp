// Global Extermination (全图灭绝计划)
//
// Sweeps both wilderness maps of Azur Promilia, teleports to clusters of Kibo
// spawn groups, clears every loaded ordinary Kibo through the game's own damage
// pipeline, never kills special Kibo, then re-reads the game's whole-map entity
// list to catch what the sweep missed. Loops across the two maps and waits out
// the respawn timer.
//
// The damage path is vendored from the Cabbird plugin_support headers
// (upstream origin/main, CombatTools 1.1.0) and only depends on the public
// CabbirdSDK. Target selection is this plugin's own: variants and protected
// species are filtered before any entity id reaches the aura.
#include "vendor/native_aura.hpp"

#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/json.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/player_motion.h"
#include "cabbird/sdk/services/profile.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/ui_resources.h"
#include "cabbird/sdk/services/unity.h"
#include "cabbird/sdk/services/unity_method_hook.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
using Runtime = native::Runtime;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Class = CabbirdIl2CppClassV1;

// The two wilderness maps that carry monsters. 100 = Newbud Valley, 101 = Ferris City-State.
constexpr std::array<int, 2> kScenes{100, 101};
// Butterfly line (小浮蝶/浮蝶/幻蝶) and bat line (小夜蝠/夜蝠/影蝠). The quick
// route visits only these spawn points and only kills these species.
constexpr std::array<std::int32_t, 3> kButterflyPets{500043, 500044, 500045};
constexpr std::array<std::int32_t, 3> kBatPets{500573, 500574, 500575};
constexpr std::array<std::int32_t, 6> kRouteSpecies{500043, 500044, 500045, 500573, 500574, 500575};

constexpr auto kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr auto kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr auto kMonsterList =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr auto kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr auto kCampType = "Lens.Gameplay.Modules.BigWorld.ECampType";
constexpr auto kAliveState = "Lens.Gameplay.Modules.BigWorld.EEntityAliveState";
constexpr auto kSpecialType = "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType";
constexpr auto kWorldClass = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto kMapManagerClass = "Azur.Gameplay.World.WorldMapMgr";
constexpr auto kMapServiceClass = "Azur.Gameplay.World.Service.Map.MapService";
constexpr auto kPointsAsset = "assets/data/kibo_points.tsv";
constexpr auto kBossAsset = "assets/data/boss_categories.json";

// Categories of a Kibo species.
enum class Category : int { Protected = -1, Ordinary = 0, Elite = 1, Boss = 2, Weekly = 3 };
constexpr int kBossBits = (1 << static_cast<int>(Category::Elite)) |
    (1 << static_cast<int>(Category::Boss)) | (1 << static_cast<int>(Category::Weekly));
constexpr int kEncounterBits = (1 << static_cast<int>(Category::Boss)) |
    (1 << static_cast<int>(Category::Weekly));
// How long a freshly instantiated entity is observed before it may be hit. The
// special roll for a spawn group comes from the server, so hitting immediately
// would kill a special before its flags arrive. Default 1.0 s is about three
// kill passes (killInterval 0.35 s); the settings slider covers slower servers.
constexpr float kDefaultRaritySettle = 1.0f;
constexpr float kMaxRaritySettle = 5.0f;

struct Settings {
    int ordinary{1};
    int elite{0};
    int boss{0};
    int weekly{0};
    int verify{1};
    int map100{1};
    int map101{1};
    int routeMode{0};  // 0 = whole map, 1 = butterfly/bat route
    float clusterRadius{120.f};
    float killInterval{0.35f};
    int maxHits{32};
    float respawnWait{610.f};
    float rescanInterval{10.f};
    float aoiScale{6.f};
    // AOI centre scan without moving the player is the ordinary-stage path.
    int aoiScan{1};
    int createEntities{0};
    int aoiBenchmark{0};
    int planACreate{0};
    int planATestOnly{0};
    int instantKill{0};
    int humanize{1};
    // Seconds a freshly instantiated entity is watched before it may be hit.
    float raritySettle{kDefaultRaritySettle};
    bool operator==(const Settings&) const = default;
};

// 0.41.0 ordinary-stage fallback: the 0.40.x AOI-radius route and live-group
// supplement are kept in this file for research/reference, but the ordinary
// stage executes the 0.4.9 route (45 points at 120m, 500ms settle / 5s timeout,
// 8x AOI, no position takeover, no supplement). The 0.4.9 best run was 9m19s
// for 1302 kills over both maps; 0.40.2 did not beat it.
constexpr bool kLegacyOrdinarySweep = true;
constexpr float kLegacyOrdinaryAoiScale = 8.0f;

float OrdinaryAoiScale(const Settings& s) {
    if (!kLegacyOrdinarySweep) return s.aoiScale;
    return std::min(s.aoiScale, kLegacyOrdinaryAoiScale);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, ordinary, elite, boss, weekly, verify,
    map100, map101, routeMode, clusterRadius, killInterval, maxHits, respawnWait, rescanInterval,
    aoiScale, aoiScan, raritySettle, createEntities, aoiBenchmark, planACreate, planATestOnly,
    instantKill, humanize)

Json Toggle() { return {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}; }
Json Number(double minimum, double maximum) {
    return {{"type", "number"}, {"minimum", minimum}, {"maximum", maximum}};
}
Json Integer(std::uint32_t minimum, std::uint32_t maximum) {
    return {{"type", "integer"}, {"minimum", minimum}, {"maximum", maximum}};
}
Json Schema() {
    Json properties = {
        {"ordinary", Toggle()},
        {"elite", Toggle()},
        {"boss", Toggle()},
        {"weekly", Toggle()},
        {"verify", Toggle()},
        {"map100", Toggle()},
        {"map101", Toggle()},
        {"routeMode", Integer(0, 1)},
        {"clusterRadius", Number(40, 200)},
        {"killInterval", Number(0.2, 2)},
        {"maxHits", Integer(1, 64)},
        {"respawnWait", Number(60, 900)},
        {"rescanInterval", Number(5, 120)},
        {"aoiScale", Number(1, 18)},
        {"aoiScan", Toggle()},
        {"raritySettle", Number(0, kMaxRaritySettle)},
        {"createEntities", Toggle()},
        {"aoiBenchmark", Toggle()},
        {"planACreate", Toggle()},
        {"planATestOnly", Toggle()},
        {"instantKill", Toggle()},
        {"humanize", Toggle()}};
    Json required = Json::array();
    for (const auto& item : properties.items()) {
        // Settings added after schema v6 are optional so an existing stored
        // configuration still validates and keeps the user's other values.
        if (item.key() == "raritySettle") continue;
        required.push_back(item.key());
    }
    return {{"type", "object"},
            {"properties", std::move(properties)},
            {"required", std::move(required)},
            {"additionalProperties", false}};
}
bool Valid(const Settings& s) {
    const auto toggle = [](int value) { return value == 0 || value == 1; };
    return toggle(s.ordinary) && toggle(s.elite) && toggle(s.boss) && toggle(s.weekly) &&
        toggle(s.verify) && toggle(s.map100) && toggle(s.map101) && (s.routeMode == 0 || s.routeMode == 1) &&
        std::isfinite(s.clusterRadius) && s.clusterRadius >= 40.f && s.clusterRadius <= 200.f &&
        std::isfinite(s.killInterval) && s.killInterval >= 0.2f && s.killInterval <= 2.f &&
        s.maxHits >= 1 && s.maxHits <= 64 && std::isfinite(s.respawnWait) &&
        s.respawnWait >= 60.f && s.respawnWait <= 900.f && std::isfinite(s.rescanInterval) &&
        s.rescanInterval >= 5.f && s.rescanInterval <= 120.f && std::isfinite(s.aoiScale) &&
        s.aoiScale >= 1.f && s.aoiScale <= 18.f && toggle(s.aoiScan) && toggle(s.createEntities) &&
        std::isfinite(s.raritySettle) && s.raritySettle >= 0.f &&
        s.raritySettle <= kMaxRaritySettle &&
        toggle(s.aoiBenchmark) && toggle(s.planACreate) && toggle(s.planATestOnly) &&
        toggle(s.instantKill) && toggle(s.humanize);
}

CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }

class ConfigStore final {
public:
    CabbirdStatusV1 Bind(const CabbirdHostApiV1* host, std::string_view id, const Json& schema) {
        const auto config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID);
        config_ = config.get();
        if (config_ == nullptr || config_->register_schema == nullptr || config_->read == nullptr ||
            config_->write_atomic == nullptr)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        id_ = id;
        const auto text = schema.dump();
        CabbirdGenerationHandleV1 handle{};
        const auto status = config_->register_schema(config_->user, StringView(id_), kSchemaVersion,
            {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, &handle);
        if (Succeeded(status)) queue_.Bind(host, config_, id_, kSchemaVersion);
        return status;
    }
    std::optional<Json> Read() const {
        if (config_ == nullptr) return {};
        std::size_t size{};
        std::uint32_t version{};
        if (!Succeeded(config_->read(config_->user, StringView(id_), &version, {nullptr, 0}, &size)) ||
            version != kSchemaVersion || size == 0 || size > 64 * 1024)
            return {};
        std::string document(size, '\0');
        if (!Succeeded(config_->read(config_->user, StringView(id_), &version,
                {reinterpret_cast<std::uint8_t*>(document.data()), document.size()}, &size)) ||
            version != kSchemaVersion || size > document.size())
            return {};
        try { return Json::parse(document.begin(), document.begin() + static_cast<std::ptrdiff_t>(size)); }
        catch (...) { return {}; }
    }
    bool Queue(const Json& value) { return queue_.Queue(value.dump()); }
    bool Stop() noexcept { return queue_.Flush(); }

private:
    static constexpr std::uint32_t kSchemaVersion = 6;
    const CabbirdConfigServiceV1* config_{};
    std::string id_;
    ConfigSaveQueue queue_;
};

struct ProfileIds {
    std::uint32_t element{}, formula{};
    // Species rarity from TDPet.petrare at or above this value is protected.
    // 0 disables the check (the packaged profile sets it).
    std::uint32_t rarePetRarity{};
    std::vector<std::uint32_t> protectedPets;
};

// profile/compatibility.profile.json, read through the host profile service.
std::optional<ProfileIds> LoadProfileIds(const CabbirdHostApiV1* host) {
    const auto profile = Host(host).Query<CabbirdProfileServiceV1>(CABBIRD_PROFILE_SERVICE_V1_ID);
    const auto json = Host(host).Query<CabbirdJsonServiceV1>(CABBIRD_JSON_SERVICE_V1_ID);
    if (!profile || profile->load == nullptr || !json || json->object_find == nullptr ||
        json->number_value == nullptr || json->release == nullptr)
        return {};
    CabbirdGenerationHandleV1 document{};
    const auto status = profile->load(profile->user, StringView("compatibility.profile.json"), &document);
    if (!Succeeded(status) || document.id == 0) return {};
    struct ReleaseDocument {
        const CabbirdJsonServiceV1* service;
        CabbirdGenerationHandleV1 handle;
        ~ReleaseDocument() { if (handle.id != 0) service->release(service->user, handle); }
    } release{json.get(), document};
    const auto find = [&](CabbirdGenerationHandleV1 parent, const char* key,
                          CabbirdGenerationHandleV1* child) {
        *child = {};
        return Succeeded(json->object_find(json->user, parent, StringView(key), child)) &&
            child->id != 0;
    };
    CabbirdGenerationHandleV1 layout{};
    if (!find(document, "layout", &layout)) return {};
    struct ReleaseLayout {
        const CabbirdJsonServiceV1* service;
        CabbirdGenerationHandleV1 handle;
        ~ReleaseLayout() { if (handle.id != 0) service->release(service->user, handle); }
    } releaseLayout{json.get(), layout};
    ProfileIds ids;
    const auto number = [&](const char* key, std::uint32_t* value, bool allowZero = false) {
        CabbirdGenerationHandleV1 child{};
        if (!find(layout, key, &child)) return false;
        struct ReleaseChild {
            const CabbirdJsonServiceV1* service;
            CabbirdGenerationHandleV1 handle;
            ~ReleaseChild() { if (handle.id != 0) service->release(service->user, handle); }
        } releaseChild{json.get(), child};
        double parsed{};
        if (!Succeeded(json->number_value(json->user, child, &parsed))) return false;
        if (parsed < (allowZero ? 0.0 : 1.0) || parsed > 4294967295.0) return false;
        *value = static_cast<std::uint32_t>(parsed);
        return true;
    };
    if (!number("elementId", &ids.element) || !number("formulaId", &ids.formula)) return {};
    number("rarePetRarity", &ids.rarePetRarity, true);
    for (int index = 1; index <= 8; ++index) {
        char key[24]{};
        std::snprintf(key, sizeof(key), "protectedPet%d", index);
        std::uint32_t pet{};
        if (number(key, &pet, true) && pet > 0) ids.protectedPets.push_back(pet);
    }
    return ids;
}

// ---------------------------------------------------------------------------
// Species categories
// ---------------------------------------------------------------------------

struct BossTable {
    std::set<std::int32_t> boss, elite, weekly, protectedPets, knownPets;
    std::set<std::string> bossNames;
    // Protection by species rarity (TDPet.petrare). 0 disables it. The pet-id
    // list above can only name species somebody already knew about; the rarity
    // number also covers a species a data update adds.
    std::uint32_t rarePetRarity{};
    // petId -> petrare, filled lazily and kept for the whole session.
    mutable std::map<std::int32_t, std::int32_t> speciesRarity;

    Category Of(std::int32_t petId) const {
        if (petId <= 0 || protectedPets.count(petId) != 0) return Category::Protected;
        if (weekly.count(petId) != 0) return Category::Weekly;
        if (boss.count(petId) != 0) return Category::Boss;
        if (elite.count(petId) != 0) return Category::Elite;
        return Category::Ordinary;
    }
    bool Known(std::int32_t petId) const { return knownPets.count(petId) != 0; }
    bool IsBossByName(const std::string& name) const {
        return !name.empty() && bossNames.count(name) != 0;
    }
};

BossTable LoadBossTable(const std::filesystem::path& file, const std::vector<std::uint32_t>& protectedPets,
                        std::uint32_t rarePetRarity) {
    BossTable table;
    table.rarePetRarity = rarePetRarity;
    for (const auto pet : protectedPets) table.protectedPets.insert(static_cast<std::int32_t>(pet));
    // These two never enter a damage pipeline even when the profile misses them.
    table.protectedPets.insert(500220);
    table.protectedPets.insert(500313);
    try {
        std::ifstream input(file, std::ios::binary);
        if (input) {
            Json document;
            input >> document;
            const auto readList = [&](const char* key, std::set<std::int32_t>& target) {
                if (!document.contains(key) || !document[key].is_array()) return;
                for (const auto& value : document[key]) {
                    if (!value.is_number_integer()) continue;
                    const auto pet = value.get<std::int64_t>();
                    if (pet > 0 && pet <= 2147483647) target.insert(static_cast<std::int32_t>(pet));
                }
            };
            readList("boss", table.boss);
            readList("elite", table.elite);
            readList("weekly", table.weekly);
            readList("protected", table.protectedPets);
            if (document.contains("bossNames") && document["bossNames"].is_array()) {
                for (const auto& value : document["bossNames"])
                    if (value.is_string()) table.bossNames.insert(value.get<std::string>());
            }
        }
    } catch (...) {}
    // The packaged table wins over the profile only for its own lists; the
    // profile's protected ids were already merged above.
    table.knownPets = table.boss;
    table.knownPets.insert(table.elite.begin(), table.elite.end());
    table.knownPets.insert(table.weekly.begin(), table.weekly.end());
    table.knownPets.insert(table.protectedPets.begin(), table.protectedPets.end());
    return table;
}

// ---------------------------------------------------------------------------
// Static whole-map spawn table
// ---------------------------------------------------------------------------

struct SpawnPoint {
    int scene{};
    char kind{};
    double x{}, y{}, z{};
    std::int32_t petId{};
};

std::vector<SpawnPoint> LoadSpawnPoints(const std::filesystem::path& file, BossTable& table) {
    std::vector<SpawnPoint> points;
    std::ifstream input(file, std::ios::binary);
    if (!input) return points;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::array<std::string, 8> cells{};
        std::size_t count{};
        std::size_t start{};
        while (count < cells.size()) {
            const auto next = line.find('\t', start);
            cells[count++] = line.substr(start, next == std::string::npos
                ? std::string::npos : next - start);
            if (next == std::string::npos) break;
            start = next + 1;
        }
        if (count < 6) continue;
        const int scene = static_cast<int>(std::strtol(cells[0].c_str(), nullptr, 10));
        if (scene != 100 && scene != 101) continue;
        const char kind = cells[1].empty() ? '?' : cells[1][0];
        const double x = std::strtod(cells[2].c_str(), nullptr);
        const double y = std::strtod(cells[3].c_str(), nullptr);
        const double z = std::strtod(cells[4].c_str(), nullptr);
        const auto petId = static_cast<std::int32_t>(std::strtol(cells[5].c_str(), nullptr, 10));
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
        if (petId <= 0 || table.Of(petId) == Category::Protected) continue;
        table.knownPets.insert(petId);
        points.push_back(SpawnPoint{scene, kind, x, y, z, petId});
    }
    return points;
}

// ---------------------------------------------------------------------------
// Game-domain world and entity access
// ---------------------------------------------------------------------------

struct Vector3 {
    float x{}, y{}, z{};
};

struct WorldView {
    Object* world{};
    Object* scene{};
    Object* map{};
    // Azur.Gameplay.MapManager.MapManager holds the map store (the whole-map pet list).
    Object* storeManager{};
    // Azur.Gameplay.World.WorldMapMgr answers where an object is created.
    Object* worldManager{};
};

bool OpenWorld(Runtime& r, WorldView& view, std::string& detail) {
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* getWorld = r.TryMethod(worldClass, "get_Instance", "@ref", {}, true);
        if (!getWorld) { detail = "AzurWorld.get_Instance unavailable"; return false; }
        view.world = r.Invoke(getWorld);
        if (!view.world) { detail = "AzurWorld instance null"; return false; }
        const Method* getService = r.TryMethod(worldClass, "get_service", "@ref", {}, true);
        if (!getService) { detail = "AzurWorld.get_service unavailable"; return false; }
        view.scene = r.Invoke(getService);
        if (!view.scene) { detail = "SceneService null"; return false; }
        auto* sceneClass = r.Api().v1.il2cpp_object_get_class(view.scene);
        auto* mapField = r.TryField(sceneClass, "map", "@ref");
        if (!mapField) { detail = "SceneService.map unavailable"; return false; }
        view.map = r.Read<Object*>(view.scene, mapField);
        if (!view.map) { detail = "MapService null"; return false; }
        const Method* getStoreManager = r.TryMethod(worldClass, "get_MapMgr", "@ref", {}, true);
        if (getStoreManager) view.storeManager = r.Invoke(getStoreManager);
        if (!view.storeManager) {
            // The manager used to live in its own namespace.
            try {
                auto* oldClass = r.Class("Azur.Gameplay.MapManager.MapManager");
                if (const Method* instance = r.TryMethod(oldClass, "get_Instance", "@ref", {}, true))
                    view.storeManager = r.Invoke(instance);
            } catch (...) {}
        }
        const Method* getWorldManager = r.TryMethod(worldClass, "get_WorldMapMgr", "@ref", {}, true);
        if (getWorldManager) view.worldManager = r.Invoke(getWorldManager);
        if (!view.worldManager) view.worldManager = view.storeManager;
        if (!view.storeManager && !view.worldManager) {
            detail = "AzurWorld map managers unavailable";
            return false;
        }
        return true;
    } catch (const std::exception& error) {
        detail = error.what();
        return false;
    }
}

int CurrentScene(Runtime& r, const WorldView& view) {
    try {
        auto* worldClass = r.Api().v1.il2cpp_object_get_class(view.world);
        const Method* method = r.TryMethod(worldClass, "get_CurWorldId", "System.Int32");
        if (!method) return 0;
        auto* boxed = r.Invoke(method, view.world);
        return boxed ? r.Value<std::int32_t>(boxed) : 0;
    } catch (...) { return 0; }
}

bool ScenePrepared(Runtime& r, const WorldView& view) {
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        const Method* method = r.TryMethod(mapClass, "get_IsScenePrepared", "System.Boolean");
        if (!method) return false;
        auto* boxed = r.Invoke(method, view.map);
        return boxed && r.Value<bool>(boxed);
    } catch (...) { return false; }
}

struct RuntimePet {
    std::int32_t objectId{}, groupId{}, petId{}, specialType{}, mapId{};
    double x{}, y{}, z{};
    bool hasPosition{};
};

bool ReadRuntimePetList(Runtime& r, const WorldView& view, std::vector<RuntimePet>& out,
                        std::string& detail) {
    out.clear();
    try {
        const auto& api = r.Api().v1;
        Object* store{};
        Object* storeManager = view.storeManager ? view.storeManager : view.worldManager;
        auto* managerClass = api.il2cpp_object_get_class(storeManager);
        for (const char* name : {"GetMapStore", "get_mapStore"}) {
            const Method* method = r.TryMethod(managerClass, name, "@ref");
            if (!method) continue;
            store = r.Invoke(method, storeManager);
            if (store) break;
        }
        if (!store) { detail = "MapManager.GetMapStore returned null"; return false; }
        Object* list{};
        auto* storeClass = api.il2cpp_object_get_class(store);
        for (const char* name : {"m_specialPets", "m_specialPets_sunc"}) {
            auto* field = r.TryField(storeClass, name, "@ref");
            if (!field) continue;
            list = r.Read<Object*>(store, field);
            if (list) break;
        }
        if (!list) { detail = "MapStore.m_specialPets is null"; return false; }
        auto* listClass = api.il2cpp_object_get_class(list);
        const Method* countMethod = r.TryMethod(listClass, "get_Count", "System.Int32");
        const Method* itemMethod = r.TryMethod(listClass, "get_Item", "@ref", {"System.Int32"});
        if (!countMethod || !itemMethod) { detail = "special pet list accessors unavailable"; return false; }
        const auto count = r.Value<std::int32_t>(r.Invoke(countMethod, list));
        if (count <= 0) { detail = "special pet list empty"; return true; }
        if (count > 200000) { detail = "special pet list too large"; return false; }

        const auto readInt = [&](Object* object, const char* name, std::int32_t& value) {
            auto* cls = api.il2cpp_object_get_class(object);
            for (const char* type : {"System.Int32", "System.UInt32"}) {
                const Method* method = r.TryMethod(cls, name, type);
                if (!method) continue;
                auto* boxed = r.Invoke(method, object);
                if (!boxed) return false;
                if (std::string_view(type) == "System.Int32") value = r.Value<std::int32_t>(boxed);
                else value = static_cast<std::int32_t>(r.Value<std::uint32_t>(boxed));
                return true;
            }
            return false;
        };
        const auto createPosition = [&](std::int32_t id, Vector3& value) {
            Object* worldManager = view.worldManager ? view.worldManager : view.storeManager;
            auto* cls = api.il2cpp_object_get_class(worldManager);
            const Method* method = r.TryMethod(cls, "GetWorldMapCreatePos", "System.Boolean",
                {"System.Int32", "UnityEngine.Vector3&"});
            if (!method) return false;
            Vector3 local{};
            auto* boxed = r.Invoke(method, worldManager, {&id, &local});
            if (!boxed || !r.Value<bool>(boxed)) return false;
            value = local;
            return true;
        };

        out.reserve(static_cast<std::size_t>(count));
        for (std::int32_t index = 0; index < count; ++index) {
            auto i = index;
            Object* item = r.Invoke(itemMethod, list, {&i});
            if (!item) continue;
            RuntimePet pet;
            if (!readInt(item, "get_objId", pet.objectId) || pet.objectId <= 0) continue;
            readInt(item, "get_groupId", pet.groupId);
            if (!readInt(item, "get_petId", pet.petId) || pet.petId <= 0) continue;
            readInt(item, "get_specialType", pet.specialType);
            readInt(item, "get_mapId", pet.mapId);
            Vector3 position{};
            if (createPosition(pet.objectId, position) &&
                std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z) &&
                !(position.x == 0.f && position.y == 0.f && position.z == 0.f)) {
                pet.x = position.x;
                pet.y = position.y;
                pet.z = position.z;
                pet.hasPosition = true;
            }
            out.push_back(pet);
        }
        return true;
    } catch (const std::exception& error) {
        detail = error.what();
        out.clear();
        return false;
    }
}

struct EntityInfo {
    std::int32_t id{}, version{};
    std::uint32_t index{};
    std::uint64_t uuid{};
    std::int32_t petId{};
    std::int32_t entityType{}, camp{};
    std::int32_t special{};
    std::int32_t specialParam{};
    bool flash{};
    std::int32_t colorful{};
    std::int32_t aliveState{};
    double x{}, y{}, z{};
    bool variant{};
    // Species rarity (TDPet.petrare) reached the protected threshold.
    bool rareSpecies{};
    // False when the rarity getters/fields could not be read on this entity.
    // Such an entity is never a damage target: a protection check that cannot
    // read the rarity must not silently pass.
    bool rarityReadable{true};
    std::int32_t monsterType{};
    Category category{Category::Ordinary};
};

class Access final {
public:
    Access(Runtime& runtime, const BossTable& table) : r_(runtime), table_(table) {
        std::size_t index{};
        for (const char* name : {"Monster", "KiBoMonster", "KiBoBoss"})
            kinds_[index++] = r_.Enum(kEntityType, name);
        camps_[0] = r_.Enum(kCampType, "Monster");
        camps_[1] = r_.Enum(kCampType, "Monster2");
        alive_ = r_.Enum(kAliveState, "Alive");
        eliteMonster_ = r_.Enum("Lens.Gameplay.Modules.BigWorld.EMonsterType", "Elite");
        bossMonster_ = r_.Enum("Lens.Gameplay.Modules.BigWorld.EMonsterType", "BOSS");
        index = 0;
        for (const char* name : {"Color", "Flash", "FlashAndColor", "Colorful", "FlashAndColorful"})
            rare_[index++] = r_.Enum(kSpecialType, name);
    }

    std::vector<EntityInfo> Monsters(std::size_t limit = 4096) {
        std::vector<EntityInfo> result;
        auto* list = r_.Invoke(r_.Method(kManager, "GetAllMonsters", kMonsterList, {}, true));
        if (list == nullptr) return result;
        std::vector<Object*> handles = r_.Items(list);
        if (handles.size() > limit) handles.resize(limit);
        result.reserve(handles.size());
        for (auto* handle : handles) {
            try {
                EntityInfo info;
                if (InfoOf(handle, info)) result.push_back(info);
            } catch (...) {}
        }
        return result;
    }

    bool MonsterKind(std::int32_t kind) const {
        return std::find(kinds_.begin(), kinds_.end(), kind) != kinds_.end();
    }
    // Species rarity from the game's own pet table (TDPet.petrare). -1 means it
    // could not be read. The ecosystem convention (RouteCapture, WorkKibo,
    // native_aura) is "petrare >= 8 is a rare species"; this plugin's own
    // protection is a static pet-id list, so the number is what shows whether a
    // species is missing from that list.
    std::int32_t SpeciesRarity(std::int32_t petId) {
        if (petId <= 0) return -1;
        if (const auto found = table_.speciesRarity.find(petId); found != table_.speciesRarity.end())
            return found->second;
        std::int32_t rarity = -1;
        try {
            auto* table = r_.Class("Azur.Gameplay.Table.TDPetTable");
            if (table != nullptr) {
                if (const auto* get = r_.TryMethod(table, "GetData",
                        "Azur.Gameplay.Table.TDPet", {"System.Int32", "System.Boolean"}, true)) {
                    bool errors{};
                    auto id = petId;
                    auto* row = r_.Invoke(get, nullptr, {&id, &errors});
                    if (row != nullptr) {
                        // The table exposes rarity as a property, not a field
                        // (the field named "petrare" does not exist).
                        if (auto* getter = r_.TryMethod(ClassOf(row), "get_petrare", "System.Int32"))
                            rarity = r_.Value<std::int32_t>(r_.Invoke(getter, row));
                        else if (auto* field = r_.TryField(ClassOf(row), "petrare", "System.Int32"))
                            rarity = r_.Read<std::int32_t>(row, field);
                    }
                }
            }
        } catch (...) {
            rarity = -1;
        }
        // Kept for the session: the table cannot change while the game runs.
        table_.speciesRarity[petId] = rarity;
        return rarity;
    }
    bool HostileCamp(std::int32_t camp) const {
        return std::find(camps_.begin(), camps_.end(), camp) != camps_.end();
    }
    std::uint32_t RarePetRarity() const { return table_.rarePetRarity; }
    std::int32_t EliteMonster() const { return eliteMonster_; }
    std::int32_t BossMonster() const { return bossMonster_; }

private:
    Object* Data(Object* handle) {
        if (handle == nullptr) return nullptr;
        if (!r_.Value<bool>(r_.Invoke(r_.Method(ClassOf(handle), "IsValid", "System.Boolean"), handle)))
            return nullptr;
        auto* entity = r_.Invoke(
            r_.Method(ClassOf(handle), "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity"), handle);
        return entity ? r_.Ref(entity, "data", "@ref") : nullptr;
    }
    bool InfoOf(Object* handle, EntityInfo& out) {
        auto* data = Data(handle);
        if (data == nullptr) return false;
        out.id = Value<std::int32_t>(data, "entityId", "System.Int32");
        if (out.id <= 0) return false;
        out.version = Value<std::int32_t>(data, "version", "System.Int32");
        out.index = Value<std::uint32_t>(data, "objIndex", "System.UInt32");
        out.uuid = Read<std::uint64_t>(data, "UUID", "System.UInt64");
        out.entityType = Value<std::int32_t>(data, "entityType", kEntityType);
        out.camp = Value<std::int32_t>(data, "campType", kCampType);
        out.aliveState = Value<std::int32_t>(data, "aliveState", kAliveState);
        out.petId = PetId(data);
        // Rarity is read as a set: a value that could not be read is reported
        // instead of being treated as "normal" (see EntityInfo::rarityReadable).
        out.special = 0;
        out.flash = false;
        out.colorful = 0;
        out.specialParam = 0;
        out.rarityReadable = ReadIntChecked(data, "SpecialTypeParam", out.special);
        out.rarityReadable = ReadBoolChecked(data, "IsFlash", out.flash) && out.rarityReadable;
        out.rarityReadable = ReadIntChecked(data, "ColorfulId", out.colorful) && out.rarityReadable;
        // SpecialParam (the special colour) has no getter on every build; it is
        // optional, but a non-zero value is a variant the same way ColorfulId is.
        std::int32_t specialParam = 0;
        if (ReadIntChecked(data, "SpecialParam", specialParam)) out.specialParam = specialParam;
        // EMonsterSpecialType is 0 Normal plus five variant values (1..5 per the
        // game's own ordering: Color, Flash, FlashAndColor, Star/Colorful,
        // StarAndFlash/FlashAndColorful). Match the value range so a renamed or
        // newly added member cannot slip through, and keep the name match as a
        // second check in case the range ever moves.
        const bool byRange = out.special >= 1 && out.special <= 5;
        const bool byName = std::any_of(rare_.begin(), rare_.end(),
            [&](std::int32_t value) { return value == out.special; });
        out.variant = out.flash || out.colorful > 0 || out.specialParam > 0 || byRange || byName;
        out.monsterType = OptionalInt(data, "monsterType");
        if (out.monsterType == 0) {
            if (const Method* getType = r_.TryMethod(ClassOf(data), "get_monsterType",
                    "Lens.Gameplay.Modules.BigWorld.EMonsterType")) {
                if (auto* boxed = r_.Invoke(getType, data))
                    out.monsterType = r_.Value<std::int32_t>(boxed);
            }
        }
        out.category = out.petId > 0 ? table_.Of(out.petId) : Category::Ordinary;
        const bool unknownSpecies = out.petId > 0 && !table_.Known(out.petId);
        if (out.petId <= 0 || (out.category == Category::Ordinary && unknownSpecies)) {
            // A species the packaged tables do not name yet: only a name match
            // may promote it to a boss. It never falls through to protected.
            // Non-Kibo bosses (巨刺凶鸟) have no pet id at all; their
            // EMonsterType or name identifies them as bosses.
            const auto name = NameOf(data);
            if (out.petId <= 0) {
                if (out.monsterType == bossMonster_ || table_.IsBossByName(name))
                    out.category = Category::Boss;
                else if (out.monsterType == eliteMonster_)
                    out.category = Category::Elite;
                else
                    return false;
            } else if (table_.IsBossByName(name)) {
                out.category = Category::Boss;
            }
        }
        // Species-level rarity protection: 星云伊欧 / 绒心布里尼 and any other
        // species the pet table marks as rare. They carry no shiny/variant flag,
        // so this is the only mark they have.
        if (table_.rarePetRarity > 0 && out.petId > 0)
            out.rareSpecies = SpeciesRarity(out.petId) >=
                static_cast<std::int32_t>(table_.rarePetRarity);
        const auto point = Position(data);
        out.x = point[0];
        out.y = point[1];
        out.z = point[2];
        return true;
    }
    std::int32_t PetId(Object* data) {
        std::string type;
        if (const auto* getter = OptionalGetter(data, "config", type)) {
            auto* config = r_.Invoke(getter, data);
            if (config != nullptr) {
                if (const auto* pet = r_.TryMethod(ClassOf(config), "get_petId", "System.Int32")) {
                    const auto value = r_.Value<std::int32_t>(r_.Invoke(pet, config));
                    if (value > 0) return value;
                }
            }
        }
        return 0;
    }
    std::string NameOf(Object* data) {
        try {
            std::string type;
            const auto* getter = OptionalGetter(data, "config", type);
            if (getter == nullptr) return {};
            auto* config = r_.Invoke(getter, data);
            if (config == nullptr) return {};
            auto* configClass = ClassOf(config);
            Object* name = nullptr;
            if (const auto* nameGetter = r_.TryMethod(configClass, "get_name", "@ref")) {
                name = r_.Invoke(nameGetter, config);
            } else if (auto* field = r_.TryField(configClass, "name", "@ref")) {
                name = r_.Read<Object*>(config, field);
            }
            if (name == nullptr) return {};
            if (r_.TypeName(name) == "System.String") {
                const auto text = r_.View().ReadString(name, 256);
                return text ? *text : std::string{};
            }
            const auto* valueGetter = r_.TryMethod(ClassOf(name), "get_value", "System.String");
            if (valueGetter == nullptr) return {};
            Object* text = r_.Invoke(valueGetter, name);
            if (text == nullptr) return {};
            const auto value = r_.View().ReadString(text, 256);
            return value ? *value : std::string{};
        } catch (...) {
            return {};
        }
    }
    std::array<double, 3> Position(Object* data) {
        auto* box = r_.Invoke(r_.Method(ClassOf(data), "GetPosition", "UnityEngine.Vector3"), data);
        return {static_cast<double>(r_.Read<float>(box, "x", "System.Single")),
            static_cast<double>(r_.Read<float>(box, "y", "System.Single")),
            static_cast<double>(r_.Read<float>(box, "z", "System.Single"))};
    }
    Class* ClassOf(Object* object) {
        return object ? r_.Api().v1.il2cpp_object_get_class(object) : nullptr;
    }
    template <class T>
    T Value(Object* object, const char* name, const char* type) {
        const auto getter = std::string("get_") + name;
        return r_.Value<T>(r_.Invoke(r_.Method(ClassOf(object), getter, type), object), type);
    }
    template <class T>
    T Read(Object* object, const char* name, const char* type) {
        return r_.Read<T>(object, name, type);
    }
    const Method* OptionalGetter(Object* object, const char* name, std::string& type) {
        if (object == nullptr) return nullptr;
        const auto getter = std::string("get_") + name;
        const auto* candidate = r_.TryMethod(ClassOf(object), getter, "@value");
        if (candidate == nullptr) candidate = r_.TryMethod(ClassOf(object), getter, "@ref");
        if (candidate == nullptr) return nullptr;
        type = r_.TypeName(r_.Api().v1.il2cpp_method_get_return_type(candidate));
        return r_.Method(ClassOf(object), getter, type);
    }
    std::int32_t OptionalInt(Object* object, const char* name) {
        std::string type;
        const auto* method = OptionalGetter(object, name, type);
        if (method == nullptr) return 0;
        if (type != "System.Int32" && type != kSpecialType) return 0;
        return r_.Value<std::int32_t>(r_.Invoke(method, object), type);
    }
    bool OptionalBool(Object* object, const char* name) {
        std::string type;
        const auto* method = OptionalGetter(object, name, type);
        if (method == nullptr || type != "System.Boolean") return false;
        return r_.Value<bool>(r_.Invoke(method, object));
    }
    // Same reads as OptionalInt/OptionalBool, but the caller learns whether the
    // value could be read at all. The ungated variants above return 0/false on a
    // missing shape, which is indistinguishable from "this entity is normal";
    // after a game data update that silently disables protection.
    bool ReadIntChecked(Object* object, const char* name, std::int32_t& out) {
        std::string type;
        if (const auto* method = OptionalGetter(object, name, type)) {
            if (type != "System.Int32" && type != kSpecialType) return false;
            out = r_.Value<std::int32_t>(r_.Invoke(method, object), type);
            return true;
        }
        for (const char* fieldType : {"System.Int32", kSpecialType}) {
            if (auto* field = r_.TryField(ClassOf(object), name, fieldType)) {
                out = r_.Read<std::int32_t>(object, field);
                return true;
            }
        }
        return false;
    }
    bool ReadBoolChecked(Object* object, const char* name, bool& out) {
        std::string type;
        if (const auto* method = OptionalGetter(object, name, type)) {
            if (type != "System.Boolean") return false;
            out = r_.Value<bool>(r_.Invoke(method, object));
            return true;
        }
        if (auto* field = r_.TryField(ClassOf(object), name, "System.Boolean")) {
            out = r_.Read<bool>(object, field);
            return true;
        }
        return false;
    }

    Runtime& r_;
    const BossTable& table_;
    std::array<std::int32_t, 3> kinds_{};
    std::array<std::int32_t, 2> camps_{};
    std::array<std::int32_t, 5> rare_{};
    std::int32_t alive_{};
    std::int32_t eliteMonster_{};
    std::int32_t bossMonster_{};
};

// ---------------------------------------------------------------------------
// Plugin context
// ---------------------------------------------------------------------------

enum class Phase { Idle, Scan, Travel, Settle, Kill, Switch, Wait, Restore };

// Visit kinds of one map: clustered groups, lone groups, explicit route points.
enum class Stage : int { Cluster = 1, Lone = 2, Route = 4 };

// One position the sweep teleports to. Clusters kill every loaded Kibo around
// the spot; a lone group is the same thing at a smaller scale.
struct Visit {
    int scene{};
    double x{}, y{}, z{};
    int groups{};
    Stage stage{Stage::Lone};
    bool boss{};  // a boss spawn: the encounter may need the CG to start first
    int petId{};  // nearest static b-point pet id, used to follow roaming bosses
    bool anyBoss{};  // a daily/extra boss stop: accept any Boss entity near the stop
};

struct AoiCandidate {
    int objectId{};
    double x{}, y{}, z{};
};

struct LiveEnemyGroup {
    int objectId{};
    int units{};
    int aliveUnits{};
    double x{}, z{};
};

bool CollectLiveEnemyGroups(Runtime& runtime, double centerX, double centerZ,
                            std::vector<LiveEnemyGroup>& groups, int& totalUnits,
                            double& farthest, std::string* error = nullptr);

struct TravelState {
    bool active{};
    std::uint64_t entity{};
    std::uint32_t baseline{};
    double target[3]{};
    Clock::time_point deadline{};
};

struct SwitchState {
    bool active{};
    int target{};
    Clock::time_point deadline{};
    bool requested{};
};

// An entity this spot has already hit. Its aliveState at the moment of the
// first hit is the baseline; any later value means the death was processed.
struct StruckEntity {
    std::uint64_t uuid{};
    std::int32_t state{};
    std::int32_t petId{};
    bool boss{};
    int hits{};
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    const CabbirdUnityPlayerMotionServiceV1* motion{};
    const CabbirdUnityMethodHookServiceV1* hooks{};
    const CabbirdUnityDumpServiceV1* dump{};
    std::filesystem::path directory;
    std::filesystem::path probeDirectory;
    int dumpIndex{};
    bool dumpPending{};
    CabbirdGenerationHandleV1 window{}, cleanup{}, hold{};
    CabbirdUnityMethodHookInfoV1 deathHook{sizeof(CabbirdUnityMethodHookInfoV1)};
    std::atomic_bool deathHookActive{};
    CabbirdUnityMethodHookInfoV1 presenceHook{sizeof(CabbirdUnityMethodHookInfoV1)};
    std::atomic_bool presenceHookActive{};
    CabbirdUnityMethodHookInfoV1 storyHook{sizeof(CabbirdUnityMethodHookInfoV1)};
    std::atomic_bool storyHookActive{};
    std::atomic_bool storySuppressArmed{};
    std::atomic<std::int64_t> storySuppressUntilMs{};
    std::atomic<std::int32_t> storySuppressAttemptedId{};
    std::atomic<std::int32_t> storySuppressedId{};
    std::atomic<std::uintptr_t> pendingStoryDelegate{};
    std::atomic<std::int32_t> pendingStoryId{};
    std::atomic<std::uint64_t> storySuppressCount{};
    int storySuppressFailedLoggedId{};
    std::atomic_bool presenceTargetValid{};
    std::atomic_bool advanceNow{};
    Clock::time_point advanceAt{};
    std::atomic<std::int32_t> presenceTarget[3]{};
    std::atomic<std::uint64_t> presenceUuid{};
    std::uintptr_t presenceStateClass{};
    std::uint32_t phMsgId{}, phProtoData{}, phStateMove{}, phMoves{}, phMapId{};
    std::uint32_t phBytes{};
    std::uint32_t phItemUuid{}, phItemInfo{}, phPos{}, phAxes[3]{};
    std::atomic<std::uint64_t> presencePackets{}, presenceRewrites{};
    std::atomic<std::uint64_t> netSendCalls{}, stateUpdatePackets{};
    std::atomic<std::int32_t> lastProtocol{-1};
    std::atomic<std::uintptr_t> lastClass{};
    std::atomic<std::int32_t> diagMsgId{-1}, diagBytes{-1}, diagProto{-1};
    std::atomic<std::int32_t> diagCount{-1}, diagMatch{-1}, diagPos{-1};
    std::atomic<std::uint64_t> diagUuid{}, diagOwner{};
    Clock::time_point presenceLogAt{};
    bool hookAttempted{};
    std::set<std::int32_t> deathCounted;
    // Per-spot evidence: which species were killed, and why the other entities
    // were not damage targets. Both are logged once when the spot ends.
    struct PetKillSlot {
        std::atomic<std::int32_t> pet{0};
        std::atomic<std::int32_t> count{0};
    };
    std::array<PetKillSlot, 32> petKills{};
    std::atomic<int> petKillOverflow{0};
    std::atomic<int> filterVariant{0};
    std::atomic<int> filterProtected{0};
    std::atomic<int> filterUnreadable{0};
    std::atomic<int> filterSwitch{0};
    // Rarity settle. The special roll for a spawn group arrives from the server
    // after the entity exists, so an entity is not a damage target during its
    // first seconds: otherwise a special can be killed before its flags land.
    std::map<std::int32_t, Clock::time_point> firstSeen;
    std::map<std::int32_t, bool> seenVariant;
    std::set<std::int32_t> variantSkippedIds;
    int lateFlipLogs{};
    int settleSkipped{};
    // Whole-sweep variety: distinct entities observed and how many were variants.
    std::set<std::int32_t> sweepSeen;
    std::set<std::int32_t> sweepVariants;
    bool aoiScaleApplied{};
    bool aoiMoved{};
    bool aoiPending{};
    int aoiImportantRange{};
    int aoiOtherRange{};
    int aoiFlyRange{};
    int aoiCoverageRadius{};
    std::vector<AoiCandidate> aoiCandidates;
    double aoiPlannedCoverage{};
    double aoiMeasuredCoverage{};
    int aoiVisitGroups{};
    int aoiVisitUnits{};
    int aoiVisitMatched{};
    double aoiVisitFarthest{};
    bool aoiVisitGroupsValid{};
    int visitTargetPeak{};
    int aoiEmptyCenters{};
    int aoiStaticPass{};
    std::uint64_t aoiStaticPassKillsStart{};
    bool aoiMainSweepDone{};
    bool aoiSupplementActive{};
    int aoiSupplementCenters{};
    int aoiSupplementZero{};
    std::vector<std::pair<double, double>> aoiSupplementSkipped;
    Clock::time_point aoiVisitStart{};
    Clock::time_point aoiProgressAt{};
    int killNoProgressRounds{};
    int aoiRangeProbePhase{};
    Clock::time_point aoiRangeProbeAt{};
    Clock::time_point aoiRangeProbeMoveLogAt{};
    Clock::time_point aoiRangeProbeRefreshAt{};
    Clock::time_point aoiRangeProbePhaseStart{};
    Clock::time_point aoiRangeProbeTraceAt{};
    float aoiRangeProbeOriginalScale{1.f};
    bool aoiRangeProbeFixedCenter{};
    double aoiRangeProbeCenter[3]{};
    Vector3 aoiTarget{};
    bool aoiTargetValid{};
    Clock::time_point aoiRefreshAt{};
    bool presenceActive{};
    bool presenceDone{};
    double presenceFromX{}, presenceFromZ{};
    double presenceToX{}, presenceToZ{};
    double presenceX{}, presenceZ{};
    std::uint64_t presenceTimestamp{};
    Clock::time_point presenceNext{};
    bool presenceScanActive{};
    std::uint64_t presenceScanRewritesStart{};
    Clock::time_point presenceScanRetryAt{};
    int presenceScanPulses{};
    bool benchActive{};
    bool benchDone{};
    int benchIndex{};
    int benchBest{1};
    double benchBestEntities{};
    Clock::time_point benchSwitchAt{};
    Clock::time_point benchLastTick{};
    double benchMs{};
    int benchFrames{};
    long long benchEntities{};
    bool snapshotAttempted{};
    bool planAAttempted{};
    int planAItemId{};
    bool planAItemPending{};
    int planARetries{};
    Clock::time_point planAItemAt{};
    int planACreatedId{};
    int planAObjectId{};
    int planAConfig{};
    Vector3 planAPos{};
    bool planAEntityPending{};
    bool planAEnemyAttempted{};
    int planAEntityRetries{};
    Clock::time_point planAEntityAt{};
    Clock::time_point hookRetryAt{};
    bool forcedProbeDone{};
    int rarityAuditAttempts{};
    Clock::time_point rarityAuditAt{};
    bool rarityAuditDone{};
    int rarityAuditSamples{};
    bool petTableProbed{};
    bool tableProbed{};
    bool mapNodeProbed{};
    bool countMappingProbed{};
    int countMappingProbeAttempts{};
    Clock::time_point countMappingProbeAt{};
    bool interactTried{};
    float aoiOriginalScale{1.f};
    bool ordinarySnapshotValid{};
    double ordinarySnapshotPos[3]{};
    bool restoreActive{};
    std::uint32_t restoreBaseline{};
    std::uint64_t restoreEntity{};
    double restoreTarget[3]{};
    Clock::time_point restoreDeadline{};

    std::mutex lock;
    Settings settings;
    std::atomic_bool running{};
    std::atomic_bool stopCleanupRequested{};

    std::vector<SpawnPoint> points;
    BossTable bossTable;
    std::vector<RuntimePet> runtimePets;
    bool runtimeOk{};
    std::string runtimeDetail;
    int runtimeScenePets{};
    int lastSource{};  // 0 static, 1 runtime
    int liveBossSkipped{};
    bool liveBossDataOk{};

    std::vector<Visit> route;
    std::size_t cursor{};
    int routeScene{};
    int currentScene{};
    std::vector<std::array<double, 3>> sweepPositions;
    std::atomic<int> groupsDone{};

    bool done[2]{};
    bool bossRemain[2]{};
    int mapStage{};          // 0 ordinary, 1 elite, 2 boss, 3 weekly
    bool stageOrdinary{};    // current map stage is the ordinary stage
    Clock::time_point passStarted{};
    Clock::time_point lastKillAt{};
    Clock::time_point roundStarted{};
    int loopStartScene{};
    bool passKilled{};
    Clock::time_point waitUntil{};
    bool visitBoss{};
    bool visitAoi{};       // this visit only moved the AOI window, not the player
    bool aoiTargetLogged{};
    bool bossTargetLogged{};
    bool storyPlaying{};
    std::string lastStoryState;
    Clock::time_point storyProbeAt{};
    Clock::time_point bossFieldProbeAt{};
    int storyManagerSkipTried{};
    int storyPageId{};
    bool storyPageReady{};
    bool storyPageCanSkip{};
    bool storyTableProbed{};
    Clock::time_point storyTableProbeAt{};
    bool bossRefined{};
    Clock::time_point bossRefineAt{};
    Stage visitStage{Stage::Lone};
    std::uint64_t visitKillsStart{};
    std::uint64_t visitBossKillsStart{};
    std::map<std::int32_t, StruckEntity> struck;
    std::set<std::int32_t> killedIds;
    std::set<std::uint64_t> killedUuids;
    int teleportFailures{};
    bool enumLogged{};
    bool stateLogged{};
    bool probed{};
    Clock::time_point nextScan{};
    Clock::time_point settleAt{}, settleDeadline{}, nextKill{};
    Clock::time_point aoiLoadUntil{};
    TravelState travel;
    SwitchState switching;
    Phase phase{Phase::Idle};
    int killRounds{};
    int emptyRounds{};
    int lastEntities{};
    int lastTargets{};
    std::atomic<std::uint64_t> kills{};
    std::atomic<std::uint64_t> butterflyKills{};
    std::atomic<std::uint64_t> batKills{};
    std::atomic<std::uint64_t> otherKills{};
    std::atomic<std::uint64_t> bossKills{};
    std::string current;

    std::string auraError;
    std::string lastError;
    native::Cache cache;
    native_aura::Aura aura;
};

std::atomic<Context*> g_context{};

// Death event hook: EntityManager.OnEntityDead(System.Int32, System.Boolean) is
// the game's own death notification (it also feeds AddOnEntityDeadHandler), so
// every death of an entity this spot has struck is counted exactly once.
void __fastcall DeathDetour(std::int32_t id, bool server, const Method* method) noexcept {
    auto* c = g_context.load(std::memory_order_acquire);
    if (c == nullptr) return;
    using Fn = void(__fastcall*)(std::int32_t, bool, const Method*);
    const auto original = reinterpret_cast<Fn>(c->deathHook.original);
    CabbirdGenerationHandleV1 lease{};
    const bool leased = c->hooks != nullptr &&
        Succeeded(c->hooks->begin_callback(c->hooks->user, c->deathHook.handle, &lease));
    if (leased) {
        try {
            const auto found = c->running.load(std::memory_order_acquire) &&
                    c->deathHookActive.load(std::memory_order_acquire)
                ? c->struck.find(id) : c->struck.end();
            if (found != c->struck.end() && c->deathCounted.insert(id).second) {
                c->kills.fetch_add(1, std::memory_order_relaxed);
                // Which species died at this spot: the species names the
                // protection table, so the log must name the species too.
                const std::int32_t killedPet = found->second.petId;
                if (killedPet > 0) {
                    bool recorded = false;
                    for (auto& slot : c->petKills) {
                        if (slot.pet.load(std::memory_order_relaxed) == killedPet) {
                            slot.count.fetch_add(1, std::memory_order_relaxed);
                            recorded = true;
                            break;
                        }
                        if (slot.pet.load(std::memory_order_relaxed) == 0) {
                            slot.pet.store(killedPet, std::memory_order_relaxed);
                            slot.count.store(1, std::memory_order_relaxed);
                            recorded = true;
                            break;
                        }
                    }
                    if (!recorded) c->petKillOverflow.fetch_add(1, std::memory_order_relaxed);
                }
                if (std::find(kButterflyPets.begin(), kButterflyPets.end(), found->second.petId) !=
                    kButterflyPets.end()) {
                    c->butterflyKills.fetch_add(1, std::memory_order_relaxed);
                } else if (std::find(kBatPets.begin(), kBatPets.end(), found->second.petId) !=
                    kBatPets.end()) {
                    c->batKills.fetch_add(1, std::memory_order_relaxed);
                } else {
                    c->otherKills.fetch_add(1, std::memory_order_relaxed);
                }
                if (!c->stageOrdinary && c->visitBoss && found->second.boss)
                    c->bossKills.fetch_add(1, std::memory_order_relaxed);
                const auto killNow = Clock::now();
                if (!c->passKilled) {
                    c->passStarted = killNow;
                    c->passKilled = true;
                }
                c->lastKillAt = killNow;
                if (c->visitBoss && found->second.boss) {
                    c->advanceNow.store(true);
                    c->advanceAt = Clock::now() + std::chrono::seconds(8);
                }
            }
        } catch (...) {}
    }
    try {
        if (original != nullptr) original(id, server, method);
    } catch (...) {}
    if (leased) static_cast<void>(c->hooks->end_callback(c->hooks->user, lease));
}

bool InstallDeathHook(Context& c, Runtime& r) {
    if (c.hooks == nullptr || c.deathHook.handle.id != 0) return c.deathHookActive.load();
    try {
        auto* cls = r.Class("Lens.Gameplay.Modules.BigWorld.EntityManager");
        const Method* method = r.TryMethod(cls, "OnEntityDead", "System.Void",
            {"System.Int32", "System.Boolean"}, true);
        if (method == nullptr) return false;
        CabbirdStringViewV1 args[]{StringView("System.Int32"), StringView("System.Boolean")};
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_STATIC,
            StringView("GameAssembly.dll"), StringView("Lens.Gameplay.Modules.BigWorld.EntityManager"),
            StringView("OnEntityDead"), StringView("System.Void"), args, 2};
        request.detour = reinterpret_cast<void*>(&DeathDetour);
        request.passthrough = &c.deathHook.original;
        request.label = StringView("global-extermination-death");
        c.deathHook = CabbirdUnityMethodHookInfoV1{sizeof(CabbirdUnityMethodHookInfoV1)};
        if (!Succeeded(c.hooks->create(c.hooks->user, &request, &c.deathHook))) return false;
        c.deathHookActive.store(true);
        return true;
    } catch (...) {
        return false;
    }
}

// Presence hook: the game builds StateUpdate from the real Transform; this
// rewrites only the local player's MoveInfo.pos in the outgoing packet. The
// Transform never changes, so the client camera/body stays where it is.
void __fastcall PresenceDetour(void* message, std::int32_t channel, const Method* method) noexcept {
    auto* c = g_context.load(std::memory_order_acquire);
    if (c == nullptr) return;
    using Fn = void(__fastcall*)(void*, std::int32_t, const Method*);
    const auto original = reinterpret_cast<Fn>(c->presenceHook.original);
    CabbirdGenerationHandleV1 lease{};
    const bool leased = c->hooks != nullptr &&
        Succeeded(c->hooks->begin_callback(c->hooks->user, c->presenceHook.handle, &lease));
    if (leased && c->presenceHookActive.load(std::memory_order_acquire) &&
        c->presenceTargetValid.load(std::memory_order_acquire) && message != nullptr) {
        try {
            auto read = [](std::uintptr_t address, void* out, std::size_t size) {
                std::memcpy(out, reinterpret_cast<const void*>(address), size);
            };
            auto write = [](std::uintptr_t address, const void* in, std::size_t size) {
                std::memcpy(reinterpret_cast<void*>(address), in, size);
            };
            const auto base = reinterpret_cast<std::uintptr_t>(message);
            c->diagProto.store(0);
            std::uint16_t opcode{};
            read(base + c->phMsgId, &opcode, sizeof(opcode));
            if (opcode != 0) {
                std::uintptr_t data{};
                read(base + c->phProtoData, &data, sizeof(data));
                if (data != 0) {
                    std::uintptr_t cls{};
                    read(data, &cls, sizeof(cls));
                    if (cls == c->presenceStateClass) {
                        c->stateUpdatePackets.fetch_add(1, std::memory_order_relaxed);
                        c->presencePackets.fetch_add(1);
                        std::uintptr_t move{};
                        read(data + c->phStateMove, &move, sizeof(move));
                        if (move != 0) {
                            std::uintptr_t list{};
                            std::int32_t count{};
                            read(move + c->phMoves, &list, sizeof(list));
                            if (list != 0) read(list + 24, &count, sizeof(count));
                            if (count > 0 && count <= 64) {
                                std::uintptr_t items{};
                                read(list + 16, &items, sizeof(items));
                                if (items != 0) {
                                    std::uintptr_t item{};
                                    read(items + 32, &item, sizeof(item));
                                    if (item != 0) {
                                        std::uint8_t has{};
                                        std::uint64_t uuid{};
                                        read(item + c->phItemUuid, &has, 1);
                                        read(item + c->phItemUuid + 8, &uuid, sizeof(uuid));
                                        if (has == 1 && uuid == c->presenceUuid.load()) {
                                            std::uintptr_t info{}, position{};
                                            read(item + c->phItemInfo, &info, sizeof(info));
                                            if (info != 0)
                                                read(info + c->phPos, &position, sizeof(position));
                                            if (position != 0) {
                                                for (int axis = 0; axis < 3; ++axis) {
                                                    std::uint8_t present{};
                                                    read(position + c->phAxes[axis], &present, 1);
                                                    if (present == 1) {
                                                        std::int32_t value =
                                                            c->presenceTarget[axis].load();
                                                        write(position + c->phAxes[axis] + 4, &value,
                                                            sizeof(value));
                                                        c->presenceRewrites.fetch_add(1);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } catch (...) {}
    }
    try {
        if (original != nullptr) original(message, channel, method);
    } catch (...) {}
    if (leased) static_cast<void>(c->hooks->end_callback(c->hooks->user, lease));
}

// SendMessage is the public send path used by gameplay; SendMsg is private and
// was never called by the current build.
void __fastcall PresenceSendDetour(std::int32_t protocol, void* data, void* callback,
                                   bool mask, std::int32_t channel,
                                   const Method* method) noexcept {
    auto* c = g_context.load(std::memory_order_acquire);
    if (c == nullptr) return;
    c->netSendCalls.fetch_add(1, std::memory_order_relaxed);
    c->lastProtocol.store(protocol, std::memory_order_relaxed);
    using Fn = void(__fastcall*)(std::int32_t, void*, void*, bool, std::int32_t,
                                 const Method*);
    const auto original = reinterpret_cast<Fn>(c->presenceHook.original);
    CabbirdGenerationHandleV1 lease{};
    const bool leased = c->hooks != nullptr &&
        Succeeded(c->hooks->begin_callback(c->hooks->user, c->presenceHook.handle, &lease));
    if (leased && c->presenceHookActive.load(std::memory_order_acquire) &&
        data != nullptr) {
        try {
            const auto base = reinterpret_cast<std::uintptr_t>(data);
            std::uintptr_t cls{};
            std::memcpy(&cls, reinterpret_cast<const void*>(base), sizeof(cls));
            c->lastClass.store(cls, std::memory_order_relaxed);
            if (cls == c->presenceStateClass) {
                c->stateUpdatePackets.fetch_add(1, std::memory_order_relaxed);
                if (c->presenceTargetValid.load(std::memory_order_acquire)) {
                    std::uintptr_t move{};
                    std::memcpy(&move, reinterpret_cast<const void*>(base + c->phStateMove),
                        sizeof(move));
                    if (move != 0) {
                        std::uintptr_t list{};
                        std::int32_t count{};
                        std::memcpy(&list, reinterpret_cast<const void*>(move + c->phMoves),
                            sizeof(list));
                        if (list != 0)
                            std::memcpy(&count, reinterpret_cast<const void*>(list + 24),
                                sizeof(count));
                        c->diagCount.store(count);
                        if (count > 0 && count <= 64) {
                            std::uintptr_t items{};
                            c->diagMatch.store(0);
                            std::memcpy(&items, reinterpret_cast<const void*>(list + 16),
                                sizeof(items));
                            for (std::int32_t index = 0; items != 0 && index < count; ++index) {
                                std::uintptr_t item{};
                                std::memcpy(&item, reinterpret_cast<const void*>(
                                    items + 32 + static_cast<std::size_t>(index) * sizeof(void*)),
                                    sizeof(item));
                                if (item == 0) continue;
                                std::uint8_t has{};
                                std::uint64_t uuid{};
                                std::memcpy(&has, reinterpret_cast<const void*>(
                                    item + c->phItemUuid), 1);
                                std::memcpy(&uuid, reinterpret_cast<const void*>(
                                    item + c->phItemUuid + 8), sizeof(uuid));
                                c->diagUuid.store(uuid);
                                c->diagOwner.store(c->presenceUuid.load());
                                if (has == 1 && uuid == c->presenceUuid.load())
                                    c->diagMatch.store(1);
                                if (has == 1 && uuid == c->presenceUuid.load()) {
                                    std::uintptr_t info{}, position{};
                                    std::memcpy(&info, reinterpret_cast<const void*>(
                                        item + c->phItemInfo), sizeof(info));
                                    if (info != 0)
                                        std::memcpy(&position, reinterpret_cast<const void*>(
                                            info + c->phPos), sizeof(position));
                                    if (position != 0)
                                        c->diagPos.store(1);
                                    if (position != 0)
                                        for (int axis = 0; axis < 3; ++axis) {
                                            std::uint8_t present{};
                                            std::memcpy(&present, reinterpret_cast<const void*>(
                                                position + c->phAxes[axis]), 1);
                                            if (present == 1) {
                                                std::int32_t value =
                                                    c->presenceTarget[axis].load();
                                                std::memcpy(reinterpret_cast<void*>(
                                                    position + c->phAxes[axis] + 4),
                                                    &value, sizeof(value));
                                                c->presenceRewrites.fetch_add(1);
                                            }
                                        }
                                }
                            }
                        }
                    }
                }
            }
        } catch (...) {}
    }
    try {
        if (original != nullptr) original(protocol, data, callback, mask, channel, method);
    } catch (...) {}
    if (leased) static_cast<void>(c->hooks->end_callback(c->hooks->user, lease));
}

// The actual wire send goes through MainChannel.Send(INetMsg); the object is a
// NetMsgData whose protoData is the StateUpdate.
void __fastcall PresenceChannelDetour(void* self, void* message,
                                      const Method* method) noexcept {
    auto* c = g_context.load(std::memory_order_acquire);
    if (c == nullptr) return;
    c->netSendCalls.fetch_add(1, std::memory_order_relaxed);
    using Fn = void(__fastcall*)(void*, void*, const Method*);
    const auto original = reinterpret_cast<Fn>(c->presenceHook.original);
    CabbirdGenerationHandleV1 lease{};
    const bool leased = c->hooks != nullptr &&
        Succeeded(c->hooks->begin_callback(c->hooks->user, c->presenceHook.handle, &lease));
    if (leased && c->presenceHookActive.load(std::memory_order_acquire) &&
        message != nullptr) {
        try {
            const auto base = reinterpret_cast<std::uintptr_t>(message);
            std::uint16_t msgId{};
            std::memcpy(&msgId, reinterpret_cast<const void*>(base + c->phMsgId),
                sizeof(msgId));
            std::uintptr_t bytesPtr{};
            std::memcpy(&bytesPtr, reinterpret_cast<const void*>(base + c->phBytes),
                sizeof(bytesPtr));
            std::int32_t bytesLen = -1;
            if (bytesPtr != 0)
                std::memcpy(&bytesLen,
                    reinterpret_cast<const void*>(bytesPtr + 24), sizeof(bytesLen));
            c->diagMsgId.store(msgId);
            c->diagBytes.store(bytesLen);
            std::uintptr_t data{};
            std::memcpy(&data, reinterpret_cast<const void*>(base + c->phProtoData),
                sizeof(data));
            if (data != 0) {
                c->diagProto.store(1);
                std::uintptr_t cls{};
                std::memcpy(&cls, reinterpret_cast<const void*>(data), sizeof(cls));
                c->lastClass.store(cls);
                if (cls == c->presenceStateClass) {
                    c->stateUpdatePackets.fetch_add(1);
                    if (c->presenceTargetValid.load(std::memory_order_acquire)) {
                        std::uintptr_t move{};
                        std::memcpy(&move, reinterpret_cast<const void*>(data + c->phStateMove),
                            sizeof(move));
                        if (move != 0) {
                            std::uintptr_t list{};
                            std::int32_t count{};
                            std::memcpy(&list, reinterpret_cast<const void*>(move + c->phMoves),
                                sizeof(list));
                            if (list != 0)
                                std::memcpy(&count, reinterpret_cast<const void*>(list + 24),
                                    sizeof(count));
                            c->diagCount.store(count);
                            if (count > 0 && count <= 64) {
                                std::uintptr_t items{};
                                std::memcpy(&items, reinterpret_cast<const void*>(list + 16),
                                    sizeof(items));
                                c->diagMatch.store(0);
                                for (std::int32_t index = 0; items != 0 && index < count; ++index) {
                                    std::uintptr_t item{};
                                    std::memcpy(&item, reinterpret_cast<const void*>(
                                        items + 32 + static_cast<std::size_t>(index) * sizeof(void*)),
                                        sizeof(item));
                                    if (item == 0) continue;
                                    std::uint8_t has{};
                                    std::uint64_t uuid{};
                                    std::memcpy(&has, reinterpret_cast<const void*>(
                                        item + c->phItemUuid), 1);
                                    std::memcpy(&uuid, reinterpret_cast<const void*>(
                                        item + c->phItemUuid + 8), sizeof(uuid));
                                    if (count == 1 && has == 1 && uuid != 0)
                                        c->presenceUuid.store(uuid);
                                    c->diagUuid.store(uuid);
                                    c->diagOwner.store(c->presenceUuid.load());
                                    if (has == 1 && uuid == c->presenceUuid.load()) {
                                        c->diagMatch.store(1);
                                        std::uintptr_t info{}, position{};
                                        std::memcpy(&info, reinterpret_cast<const void*>(
                                            item + c->phItemInfo), sizeof(info));
                                        if (info != 0)
                                            std::memcpy(&position, reinterpret_cast<const void*>(
                                                info + c->phPos), sizeof(position));
                                        if (position != 0) {
                                            c->diagPos.store(1);
                                            for (int axis = 0; axis < 3; ++axis) {
                                                std::uint8_t present{};
                                                std::memcpy(&present, reinterpret_cast<const void*>(
                                                    position + c->phAxes[axis]), 1);
                                                if (present == 1) {
                                                    std::int32_t value =
                                                        c->presenceTarget[axis].load();
                                                    std::memcpy(reinterpret_cast<void*>(
                                                        position + c->phAxes[axis] + 4),
                                                        &value, sizeof(value));
                                                    c->presenceRewrites.fetch_add(1);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } catch (...) {}
    }
    try {
        if (original != nullptr) original(self, message, method);
    } catch (...) {}
    if (leased) static_cast<void>(c->hooks->end_callback(c->hooks->user, lease));
}

void Log(Context& c, std::uint32_t level, const std::string& message);

struct StorySuppressRequest {
    Context* context{};
    void* delegate{};
    int storyId{};
    bool suppressed{};
};

CabbirdStatusV1 CABBIRD_CALL SuppressStoryHookCallback(void* user,
                                                       const CabbirdIl2CppApiV2* api) {
    auto* request = static_cast<StorySuppressRequest*>(user);
    if (request == nullptr || request->context == nullptr || api == nullptr ||
        request->delegate == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    auto* c = request->context;
    try {
        Runtime runtime(*api, &c->cache);
        auto* delegate = static_cast<Object*>(request->delegate);
        auto* delegateClass = runtime.Api().v1.il2cpp_object_get_class(delegate);
        const Method* invoke = runtime.TryMethod(delegateClass, "Invoke", "System.Void",
            {"System.Boolean", "Lens.Gameplay.Story.StoryRealEndCallbackParam"});
        if (invoke == nullptr) {
            c->storySuppressAttemptedId.store(request->storyId, std::memory_order_release);
            return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        }
        CabbirdIl2CppGCHandleV1 handle = api->v1.il2cpp_gchandle_new(delegate, false);
        if (handle == nullptr) {
            c->storySuppressAttemptedId.store(request->storyId, std::memory_order_release);
            return Status(CABBIRD_STATUS_V1_FAILED);
        }
        c->pendingStoryDelegate.store(reinterpret_cast<std::uintptr_t>(handle),
            std::memory_order_release);
        c->pendingStoryId.store(request->storyId, std::memory_order_release);
        c->storySuppressAttemptedId.store(request->storyId, std::memory_order_release);
        request->suppressed = true;
        return Ok();
    } catch (...) {
        c->storySuppressAttemptedId.store(request->storyId, std::memory_order_release);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// StoryManager.PlayStory has ten managed arguments. The hook is armed only
// while a boss target has been found and its intro story has not fired yet.
// When it fires, the story is not started; its end callback is kept alive and
// invoked on the next plugin tick. That makes the encounter flow continue as
// if the story had ended, without ever opening the timeline story page.
void __fastcall StoryPlayDetour(void* self, std::int32_t storyId, void* onRealEnd, bool flag3,
    void* loadCb, void* beginCb, void* endCb, void* playParam, bool flag8, void* startCb,
    void* canStartCb, const Method* method) noexcept {
    auto* c = g_context.load(std::memory_order_acquire);
    if (c == nullptr) return;
    using Fn = void(__fastcall*)(void*, std::int32_t, void*, bool, void*, void*, void*, void*,
        bool, void*, void*, const Method*);
    const auto original = reinterpret_cast<Fn>(c->storyHook.original);
    CabbirdGenerationHandleV1 lease{};
    const bool leased = c->hooks != nullptr &&
        Succeeded(c->hooks->begin_callback(c->hooks->user, c->storyHook.handle, &lease));
    if (!leased) {
        try {
            if (original != nullptr)
                original(self, storyId, onRealEnd, flag3, loadCb, beginCb, endCb, playParam,
                    flag8, startCb, canStartCb, method);
        } catch (...) {}
        return;
    }
    bool suppressed = false;
    if (c->storyHookActive.load(std::memory_order_acquire) &&
        c->storySuppressArmed.load(std::memory_order_acquire) && onRealEnd != nullptr &&
        storyId > 0 && c->hooks != nullptr && c->hooks->with_runtime != nullptr) {
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
        const auto until = c->storySuppressUntilMs.load(std::memory_order_acquire);
        if (until == 0 || nowMs <= until) {
            c->storySuppressAttemptedId.store(storyId, std::memory_order_release);
            StorySuppressRequest request;
            request.context = c;
            request.delegate = onRealEnd;
            request.storyId = storyId;
            CabbirdStatusV1 status = Status(CABBIRD_STATUS_V1_FAILED);
            try {
                status = c->hooks->with_runtime(c->hooks->user, lease,
                    SuppressStoryHookCallback, &request);
            } catch (...) {}
            if (Succeeded(status) && request.suppressed) suppressed = true;
        }
    }
    c->storySuppressArmed.store(false, std::memory_order_release);
    if (!suppressed) {
        try {
            if (original != nullptr)
                original(self, storyId, onRealEnd, flag3, loadCb, beginCb, endCb, playParam,
                    flag8, startCb, canStartCb, method);
        } catch (...) {}
    }
    static_cast<void>(c->hooks->end_callback(c->hooks->user, lease));
}

bool InstallStoryHook(Context& c, Runtime& r) {
    if (c.hooks == nullptr || c.storyHook.handle.id != 0) return c.storyHookActive.load();
    if (c.hooks->with_runtime == nullptr) return false;
    try {
        auto* cls = r.Class("Lens.Gameplay.Story.StoryManager");
        const Method* method = r.TryMethod(cls, "PlayStory", "System.Void",
            {"System.Int32",
             "System.Action<System.Boolean,Lens.Gameplay.Story.StoryRealEndCallbackParam>",
             "System.Boolean",
             "System.Action<Lens.Gameplay.Story.StoryReturnParam>",
             "System.Action<Lens.Gameplay.Story.StoryReturnParam>",
             "System.Action<Lens.Gameplay.Story.StoryReturnParam>",
             "Lens.Gameplay.Story.StoryCallPlayParam",
             "System.Boolean",
             "System.Action<System.Boolean>",
             "System.Func<System.Boolean>"});
        if (method == nullptr) return false;
        CabbirdStringViewV1 args[]{
            StringView("System.Int32"),
            StringView("System.Action<System.Boolean,Lens.Gameplay.Story.StoryRealEndCallbackParam>"),
            StringView("System.Boolean"),
            StringView("System.Action<Lens.Gameplay.Story.StoryReturnParam>"),
            StringView("System.Action<Lens.Gameplay.Story.StoryReturnParam>"),
            StringView("System.Action<Lens.Gameplay.Story.StoryReturnParam>"),
            StringView("Lens.Gameplay.Story.StoryCallPlayParam"),
            StringView("System.Boolean"),
            StringView("System.Action<System.Boolean>"),
            StringView("System.Func<System.Boolean>")};
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            StringView("GameAssembly.dll"), StringView("Lens.Gameplay.Story.StoryManager"),
            StringView("PlayStory"), StringView("System.Void"), args, 10};
        request.detour = reinterpret_cast<void*>(&StoryPlayDetour);
        request.passthrough = &c.storyHook.original;
        request.label = StringView("global-extermination-story");
        c.storyHook = CabbirdUnityMethodHookInfoV1{sizeof(CabbirdUnityMethodHookInfoV1)};
        if (!Succeeded(c.hooks->create(c.hooks->user, &request, &c.storyHook))) return false;
        c.storyHookActive.store(true);
        return true;
    } catch (...) {
        return false;
    }
}

void ProcessSuppressedStory(Context& c, Runtime& r, const CabbirdIl2CppApiV2* api) {
    const auto handleRaw = c.pendingStoryDelegate.exchange(0, std::memory_order_acq_rel);
    const int storyId = c.pendingStoryId.exchange(0, std::memory_order_acq_rel);
    if (handleRaw == 0) return;
    auto handle = reinterpret_cast<CabbirdIl2CppGCHandleV1>(handleRaw);
    try {
        if (api == nullptr) return;
        auto* delegate = static_cast<Object*>(api->v1.il2cpp_gchandle_get_target(handle));
        if (delegate == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss story suppress callback missing");
        } else {
            Object* param = r.New("Lens.Gameplay.Story.StoryRealEndCallbackParam");
            auto* delegateClass = r.Api().v1.il2cpp_object_get_class(delegate);
            const Method* invoke = r.TryMethod(delegateClass, "Invoke", "System.Void",
                {"System.Boolean", "Lens.Gameplay.Story.StoryRealEndCallbackParam"});
            if (invoke == nullptr) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss story suppress invoke missing");
            } else {
                bool success = true;
                Object* paramObject = param;
                r.Invoke(invoke, delegate, {&success, &paramObject});
                c.storySuppressedId.store(storyId, std::memory_order_release);
                c.storySuppressCount.fetch_add(1, std::memory_order_relaxed);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss story suppressed id=" + std::to_string(storyId));
            }
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("boss story suppress callback failed: ") + error.what());
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss story suppress callback failed");
    }
    if (api != nullptr && api->v1.il2cpp_gchandle_free != nullptr)
        api->v1.il2cpp_gchandle_free(handle);
}

bool InstallPresenceHook(Context& c, Runtime& r) {
    if (c.hooks == nullptr || c.presenceHook.handle.id != 0)
        return c.presenceHookActive.load();
    try {
        auto* cls = r.Class("Azur.Gameplay.Core.Net.MainChannel");
        if (cls == nullptr) return false;
        CabbirdStringViewV1 args[]{StringView("Azur.Gameplay.Core.Net.INetMsg")};
        const auto offset = [&](const char* type, const char* field, const char* fieldType,
                                std::uint32_t* out) {
            auto* cls = r.Class(type);
            auto* f = cls ? r.TryField(cls, field, fieldType) : nullptr;
            if (f == nullptr) return false;
            *out = r.Api().il2cpp_field_get_offset(f);
            return true;
        };
        const bool offsets =
            offset("NetMsgData", "<msgId>k__BackingField", "System.UInt16", &c.phMsgId) &&
            offset("NetMsgData", "protoData", "ProtoBuf.IExtensible", &c.phProtoData) &&
            offset("NetMsgData", "bytes", "System.Byte[]", &c.phBytes) &&
            offset("Protocal.Cs.StateUpdate", "<moveMsg>k__BackingField",
                "Protocal.Cs.MoveMsg", &c.phStateMove) &&
            offset("Protocal.Cs.MoveMsg", "<moves>k__BackingField",
                "System.Collections.Generic.List<Protocal.Cs.MoveItem>", &c.phMoves) &&
            offset("Protocal.Cs.MoveItem", "<info>k__BackingField",
                "Protocal.Cs.MoveInfo", &c.phItemInfo) &&
            offset("Protocal.Cs.MoveItem", "__pbn__uuid",
                "System.Nullable<System.UInt64>", &c.phItemUuid) &&
            offset("Protocal.Cs.MoveInfo", "<pos>k__BackingField",
                "Protocal.Cs.Position", &c.phPos) &&
            offset("Protocal.Cs.Position", "__pbn__x",
                "System.Nullable<System.Int32>", &c.phAxes[0]) &&
            offset("Protocal.Cs.Position", "__pbn__y",
                "System.Nullable<System.Int32>", &c.phAxes[1]) &&
            offset("Protocal.Cs.Position", "__pbn__z",
                "System.Nullable<System.Int32>", &c.phAxes[2]);
        if (!offsets) {
            // SpecialKiboMarkers' verified profile for the same build.
            c.phMsgId = 2; c.phProtoData = 8; c.phStateMove = 8; c.phMoves = 8;
            c.phBytes = 32;
            c.phItemUuid = 16; c.phItemInfo = 8; c.phPos = 8;
            c.phAxes[0] = 0; c.phAxes[1] = 8; c.phAxes[2] = 16;
        }
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            StringView("GameAssembly.dll"), StringView("Azur.Gameplay.Core.Net.MainChannel"),
            StringView("Send"), StringView("System.Void"), args, 1};
        request.detour = reinterpret_cast<void*>(&PresenceChannelDetour);
        request.passthrough = &c.presenceHook.original;
        request.label = StringView("global-extermination-presence");
        c.presenceHook = CabbirdUnityMethodHookInfoV1{sizeof(CabbirdUnityMethodHookInfoV1)};
        if (!Succeeded(c.hooks->create(c.hooks->user, &request, &c.presenceHook))) return false;
        c.presenceStateClass = reinterpret_cast<std::uintptr_t>(r.Class("Protocal.Cs.StateUpdate"));
        c.presenceHookActive.store(true);
        return true;
    } catch (...) {
        return false;
    }
}

void Log(Context& c, std::uint32_t level, const std::string& message) {
    if (c.core != nullptr && c.core->log != nullptr) {
        std::string_view view(message);
        if (view.size() > 256) view = view.substr(0, 256);
        c.core->log(c.core->user, level, StringView(view));
    }
}
void ReportError(Context& c, const std::string& error) {
    if (error == c.lastError) return;
    c.lastError = error;
    if (error.empty()) return;
    const std::string_view args[]{error};
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        c.text.Format("log.error", "Global Extermination failed: {0}", args));
}

std::string Format(Context& c, const char* key, const char* english,
                   std::initializer_list<std::string> arguments) {
    std::vector<std::string_view> views;
    views.reserve(arguments.size());
    for (const auto& value : arguments) views.emplace_back(value);
    return c.text.Format(key, english, std::span<const std::string_view>(views.data(), views.size()));
}

// AOI loading radius multiplier. WorldAOIMgr.AOIRangeScale is a static float
// the streaming system multiplies its create range by; raising it loads more
// entities around the player, lowering it restores the original value.
void SetAoiScale(Runtime& r, float scale) {
    try {
        auto* cls = r.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* set = r.TryMethod(cls, "set_AOIRangeScale", "System.Void",
            {"System.Single"}, true);
        if (set == nullptr) return;
        float value = scale;
        r.Invoke(set, nullptr, {&value});
    } catch (...) {}
}

int AoiCreateRange(Context& c, Runtime& r, const char* typeName) {
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* getAoi = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
        Object* aoi = getAoi ? r.Invoke(getAoi) : nullptr;
        if (aoi == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string("range ") + typeName + " aoi=null");
            return -1;
        }
        auto* aoiClass = r.Api().v1.il2cpp_object_get_class(aoi);
        const Method* method = r.TryMethod(aoiClass, "GetCreateRange", "System.Int32",
            {"Lens.Gameplay.Modules.Azur.EAOICheckType"});
        if (method == nullptr)
            method = r.TryMethod(aoiClass, "GetCreateRange", "System.Int32",
                {"Lens.Gameplay.Modules.Azur.EAOICheckType"}, true);
        if (method == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("range ") + typeName + " method=missing");
            return -1;
        }
        int type = r.Enum("Lens.Gameplay.Modules.Azur.EAOICheckType", typeName);
        auto* boxed = r.Invoke(method, aoi, {&type});
        return boxed ? r.Value<std::int32_t>(boxed) : -1;
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("range ") + typeName + " error=" + error.what());
        return -1;
    }
}

int AoiRuntimeInt(Context& c, Runtime& r, const char* methodName, const char* typeName) {
    try {
        auto* cls = r.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* method = cls
            ? r.TryMethod(cls, methodName, "System.Int32",
                {"Lens.Gameplay.Modules.Azur.EAOICheckType"}, true)
            : nullptr;
        if (method == nullptr) return -1;
        const int type = r.Enum("Lens.Gameplay.Modules.Azur.EAOICheckType", typeName);
        int typeArg = type;
        auto* boxed = r.Invoke(method, nullptr, {&typeArg});
        return boxed ? r.Value<std::int32_t>(boxed) : -1;
    } catch (...) {
        (void)c;
        return -1;
    }
}

float AoiObjectRange(Runtime& r, Object* object, const char* methodName) {
    try {
        if (object == nullptr) return -1.f;
        auto* cls = r.Api().v1.il2cpp_object_get_class(object);
        if (const Method* method = r.TryMethod(cls, methodName, "System.Int32", {})) {
            auto* boxed = r.Invoke(method, object);
            return boxed ? static_cast<float>(r.Value<std::int32_t>(boxed)) : -1.f;
        }
        const Method* method = r.TryMethod(cls, methodName, "System.Single", {});
        if (method == nullptr) return -1.f;
        auto* boxed = r.Invoke(method, object);
        return boxed ? r.Value<float>(boxed) : -1.f;
    } catch (...) {
        return -1.f;
    }
}

int ReadAoiCoverage(Context& c, Runtime& r) {
    c.aoiImportantRange = AoiCreateRange(c, r, "ImportantMonster");
    c.aoiOtherRange = AoiCreateRange(c, r, "OtherMonster");
    c.aoiFlyRange = AoiCreateRange(c, r, "FlyMonster");
    const int visibleImportant =
        AoiRuntimeInt(c, r, "GetWorldAOIDebugVisibleRange", "ImportantMonster");
    const int visibleOther =
        AoiRuntimeInt(c, r, "GetWorldAOIDebugVisibleRange", "OtherMonster");
    const int visibleFly =
        AoiRuntimeInt(c, r, "GetWorldAOIDebugVisibleRange", "FlyMonster");
    const int createImportant =
        AoiRuntimeInt(c, r, "GetCurCreateCount", "ImportantMonster");
    const int createOther =
        AoiRuntimeInt(c, r, "GetCurCreateCount", "OtherMonster");
    const int createFly =
        AoiRuntimeInt(c, r, "GetCurCreateCount", "FlyMonster");
    const int ignoreOther = AoiRuntimeInt(c, r, "GetIgnoreCount", "OtherMonster");
    float loadDist = -1.f;
    float visibleRange = -1.f;
    float enemyVisibleRange = -1.f;
    float enemyHiddenRange = -1.f;
    float getterVisibleRange = -1.f;
    float getterEnemyVisibleRange = -1.f;
    float getterEnemyHiddenRange = -1.f;
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* getAoi = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
        Object* aoi = getAoi ? r.Invoke(getAoi) : nullptr;
        if (aoi != nullptr) {
            auto* aoiClass = r.Api().v1.il2cpp_object_get_class(aoi);
            if (auto* field = r.TryField(aoiClass, "m_LoadDist", "System.Single"))
                loadDist = r.Read<float>(aoi, field);
            visibleRange = AoiObjectRange(r, aoi, "GetAOIVisibleRange");
            enemyVisibleRange = AoiObjectRange(r, aoi, "GetEnemyVisibleRange");
            enemyHiddenRange = AoiObjectRange(r, aoi, "GetEnemyInvisibleDist");
            if (const Method* getGetter = r.TryMethod(aoiClass, "get_RangeGetter", "@ref", {})) {
                Object* getter = r.Invoke(getGetter, aoi);
                if (getter != nullptr) {
                    auto* getterClass = r.Api().v1.il2cpp_object_get_class(getter);
                    const char* getterName = r.Api().il2cpp_class_get_name(getterClass);
                    std::string methods;
                    void* iterator{};
                    while (const auto* method = r.Api().v1.il2cpp_class_get_methods(
                               getterClass, &iterator)) {
                        const char* name = r.Api().v1.il2cpp_method_get_name(method);
                        if (name == nullptr) continue;
                        const std::string value(name);
                        if (value.find("Range") == std::string::npos &&
                            value.find("Visible") == std::string::npos &&
                            value.find("Enemy") == std::string::npos)
                            continue;
                        if (methods.size() > 500) break;
                        if (!methods.empty()) methods += ' ';
                        methods += value;
                    }
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "AOI range getter class=" +
                            std::string(getterName ? getterName : "?") + " methods=" +
                            (methods.empty() ? std::string("none") : methods));
                    getterVisibleRange = AoiObjectRange(r, getter, "GetAOIVisibleRange");
                    getterEnemyVisibleRange = AoiObjectRange(r, getter, "GetEnemyVisibleRange");
                    getterEnemyHiddenRange = AoiObjectRange(r, getter, "GetEnemyInvisibleDist");
                }
            }
        }
    } catch (...) {}
    int baseCoverage = 0;
    for (const int value : {c.aoiImportantRange, c.aoiOtherRange, c.aoiFlyRange}) {
        if (value <= 0) continue;
        baseCoverage = baseCoverage == 0 ? value : std::min(baseCoverage, value);
    }
    float scale = 1.f;
    try {
        auto* cls = r.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* get = cls
            ? r.TryMethod(cls, "get_AOIRangeScale", "System.Single", {}, true) : nullptr;
        if (get != nullptr) {
            auto* boxed = r.Invoke(get, nullptr);
            if (boxed != nullptr) scale = r.Value<float>(boxed);
        }
    } catch (...) {}
    // AOI actual range is being measured by the automatic AOI range probe.
    // Until that probe returns the real scale-1 and scale-8 window, keep the
    // known create-range value instead of guessing a window base.
    const int localCoverage = static_cast<int>(std::lround(baseCoverage * scale));
    // 16x/18x probe: local range reached 1008m but the farthest created
    // ordinary enemies stayed at 829m at both 16x and 18x. This is the server
    // AOI ceiling; beyond it local expansion adds no range. Plan with the
    // effective radius so the route does not assume unreachable 896-1008m
    // coverage.
    constexpr int kServerAoiCap = 829;
    const int coverage = std::min(localCoverage, kServerAoiCap);
    c.aoiCoverageRadius = coverage;
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "AOI create ranges important=" + std::to_string(c.aoiImportantRange) +
            " other=" + std::to_string(c.aoiOtherRange) +
            " fly=" + std::to_string(c.aoiFlyRange) +
            " base=" + std::to_string(baseCoverage) +
            " scale=" + std::to_string(scale) +
            " localCoverage=" + std::to_string(localCoverage) +
            " serverCap=" + std::to_string(kServerAoiCap) +
            " coverage=" + std::to_string(c.aoiCoverageRadius) +
            " debugVisible=" + std::to_string(visibleImportant) + "/" +
                std::to_string(visibleOther) + "/" + std::to_string(visibleFly) +
            " createCount=" + std::to_string(createImportant) + "/" +
                std::to_string(createOther) + "/" + std::to_string(createFly) +
            " ignoreOther=" + std::to_string(ignoreOther) +
            " loadDist=" + std::to_string(loadDist) +
            " worldRange=" + std::to_string(visibleRange) + "/" +
                std::to_string(enemyVisibleRange) + "/" + std::to_string(enemyHiddenRange) +
            " getterRange=" + std::to_string(getterVisibleRange) + "/" +
                std::to_string(getterEnemyVisibleRange) + "/" +
                std::to_string(getterEnemyHiddenRange));
    return coverage;
}

void TickAoiBenchmark(Context& c, Runtime& r, const Settings& s, Clock::time_point now) {
    if (s.aoiBenchmark == 0 || c.benchDone) return;
    if (!c.benchActive) {
        c.benchActive = true;
        c.benchIndex = 1;
        c.benchBest = 1;
        c.benchSwitchAt = now + std::chrono::seconds(10);
        c.benchLastTick = now;
        SetAoiScale(r, 1.f);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "aoi bench start at scale 1");
        return;
    }
    const double delta = std::chrono::duration<double, std::milli>(now - c.benchLastTick).count();
    c.benchLastTick = now;
    if (delta > 0.0 && delta < 1000.0) {
        c.benchMs += delta;
        ++c.benchFrames;
    }
    if (const Method* countMethod = r.TryMethod(kManager, "GetAllMonsters", kMonsterList, {}, true)) {
        auto* list = r.Invoke(countMethod, nullptr);
        if (list != nullptr) c.benchEntities += static_cast<long long>(r.Items(list).size());
    }
    if (now < c.benchSwitchAt) return;
    const double fps = c.benchFrames > 0 ? 1000.0 / (c.benchMs / c.benchFrames) : 0.0;
    const double entities = c.benchFrames > 0
        ? static_cast<double>(c.benchEntities) / c.benchFrames : 0.0;
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "aoi bench scale=" + std::to_string(c.benchIndex) + " fps=" +
            std::to_string(fps) + " entities=" + std::to_string(entities) +
            " range_important=" + std::to_string(AoiCreateRange(c, r, "ImportantMonster")) +
            " range_other=" + std::to_string(AoiCreateRange(c, r, "OtherMonster")) +
            " range_fly=" + std::to_string(AoiCreateRange(c, r, "FlyMonster")));
    if (fps >= 20.0 && entities >= c.benchBestEntities) {
        c.benchBestEntities = entities;
        c.benchBest = c.benchIndex;
    }
    c.benchMs = 0;
    c.benchFrames = 0;
    c.benchEntities = 0;
    ++c.benchIndex;
    if (c.benchIndex > 10) {
        SetAoiScale(r, static_cast<float>(c.benchBest));
        c.benchDone = true;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "aoi bench chosen scale=" + std::to_string(c.benchBest));
        return;
    }
    SetAoiScale(r, static_cast<float>(c.benchIndex));
    c.benchSwitchAt = now + std::chrono::seconds(10);
}

void ApplyAoiScale(Context& c, Runtime& r, float scale) {
    try {
        auto* cls = r.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* get = r.TryMethod(cls, "get_AOIRangeScale", "System.Single", {}, true);
        const Method* set = r.TryMethod(cls, "set_AOIRangeScale", "System.Void",
            {"System.Single"}, true);
        if (get == nullptr || set == nullptr) return;
        auto* boxed = r.Invoke(get, nullptr);
        const float original = boxed ? r.Value<float>(boxed) : 1.f;
        c.aoiOriginalScale = original;
        float value = scale;
        r.Invoke(set, nullptr, {&value});
        c.aoiScaleApplied = true;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range scale " + std::to_string(original) + " -> " + std::to_string(value));
    } catch (...) {}
}

void RestoreAoiScale(Context& c, Runtime& r) {
    if (!c.aoiScaleApplied) return;
    try {
        auto* cls = r.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* set = r.TryMethod(cls, "set_AOIRangeScale", "System.Void",
            {"System.Single"}, true);
        if (set != nullptr) {
            float value = c.aoiOriginalScale;
            r.Invoke(set, nullptr, {&value});
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI range scale restored to " + std::to_string(value));
        }
    } catch (...) {}
    c.aoiScaleApplied = false;
}

bool MoveAoi(Context& c, Runtime& r, double x, double y, double z) {
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* get = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
        Object* aoi = get ? r.Invoke(get) : nullptr;
        if (aoi == nullptr) return false;
        const Method* update = r.TryMethod(r.Api().v1.il2cpp_object_get_class(aoi), "UpdateAOI",
            "System.Void", {"UnityEngine.Vector3"}, false);
        if (update == nullptr) return false;
        Vector3 position{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        r.Invoke(update, aoi, {&position});
        const Method* force = r.TryMethod(r.Api().v1.il2cpp_object_get_class(aoi),
            "ForceCompleteLoadingAOI", "System.Void");
        if (force != nullptr) r.Invoke(force, aoi);
        c.aoiMoved = true;
        return true;
    } catch (...) {
        return false;
    }
}

// Read-only map snapshot probe plus one guarded create attempt. Everything is
// logged, and the create attempt is capped to a single object.
void TrySnapshotCreate(Context& c, Runtime& r, const WorldView& view, int scene,
                       const Settings& s) {
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        if (const Method* request = r.TryMethod(mapClass, "RequestRemoteBossRefreshInfos",
                "System.Void", {"System.Int32"})) {
            int requestScene = scene;
            r.Invoke(request, view.map, {&requestScene});
        }
        const Method* getIds = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
            {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"}, false);
        if (getIds == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "snapshot: GetObjectsIdByType unavailable");
            return;
        }
        int firstId = 0;
        Vector3 firstPoint{};
        bool firstHasPoint = false;
        for (const char* name : {"FixedEnemies", "RandomEnemies", "AffixBoss"}) {
            int type{};
            try {
                type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", name);
            } catch (...) {
                continue;
            }
            auto sceneArg = scene;
            auto typeArg = type;
            Object* list = r.Invoke(getIds, view.map, {&sceneArg, &typeArg});
            if (list == nullptr) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string("snapshot ") + name + " null");
                continue;
            }
            const auto items = r.Items(list);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("snapshot ") + name + " count=" + std::to_string(items.size()));
            for (std::size_t i = 0; i < items.size() && i < 3; ++i) {
                auto id = r.Value<std::int32_t>(items[i]);
                if (firstId == 0) firstId = id;
                Object* manager = view.worldManager ? view.worldManager : view.storeManager;
                bool hasPosition = false;
                if (manager != nullptr) {
                    const Method* pos = r.TryMethod(r.Api().v1.il2cpp_object_get_class(manager),
                        "GetWorldMapCreatePos", "System.Boolean",
                        {"System.Int32", "UnityEngine.Vector3&"});
                    if (pos != nullptr) {
                        Vector3 point{};
                        auto* boxed = r.Invoke(pos, manager, {&id, &point});
                        hasPosition = boxed != nullptr && r.Value<bool>(boxed);
                        if (hasPosition && firstId == id && !firstHasPoint) {
                            firstPoint = point;
                            firstHasPoint = true;
                        }
                    }
                }
                bool hasServer = false;
                if (const Method* server = r.TryMethod(mapClass, "GetServerData", "@ref",
                        {"System.Int32"})) {
                    hasServer = r.Invoke(server, view.map, {&id}) != nullptr;
                }
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    std::string("snapshot sample ") + name + " id=" + std::to_string(id) +
                        " pos=" + (hasPosition ? "yes" : "no") +
                        " server=" + (hasServer ? "yes" : "no"));
            }
        }
        if (s.createEntities == 0 || firstId == 0) return;
        auto* worldClass = r.Class(kWorldClass);
        const Method* getAoi = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
        Object* aoi = getAoi ? r.Invoke(getAoi) : nullptr;
        if (aoi == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "snapshot create: AOI manager unavailable");
            return;
        }
        auto* aoiClass = r.Api().v1.il2cpp_object_get_class(aoi);
        const Method* brief = r.TryMethod(aoiClass, "CreateBriefItem", "System.Int32",
            {"Lens.Gameplay.Modules.Azur.AOIBaseInfo",
             "Lens.Gameplay.Modules.Azur.AOIWorldMapCreateData"});
        if (brief == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "snapshot create: CreateBriefItem unavailable");
            return;
        }
        if (!firstHasPoint) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "snapshot create: no position for the first id");
            return;
        }
        int logic = 0;
        int source = 0;
        try { logic = r.Enum("Lens.Gameplay.Modules.Azur.EAOILogicType", "Enemy"); } catch (...) {}
        try { source = r.Enum("Lens.Gameplay.Modules.Azur.EAOIItemCreateSource", "WorldMap"); } catch (...) {}
        std::array<std::uint8_t, 0x30> info{};
        std::memcpy(info.data() + 4, &firstPoint, sizeof(firstPoint));
        std::memcpy(info.data() + 16, &logic, sizeof(logic));
        std::memcpy(info.data() + 20, &source, sizeof(source));
        const float range = 50.f;
        std::memcpy(info.data() + 28, &range, sizeof(range));
        info[32] = 1;  // ignoreAoiHeightLimit
        info[33] = 1;  // ignoreView
        std::array<std::uint8_t, 0x10> createData{};
        std::memcpy(createData.data(), &firstId, sizeof(firstId));
        createData[4] = 1;  // isFromServerSync
        Object* item = r.Invoke(brief, aoi, {info.data(), createData.data()});
        const int itemId = item ? r.Value<std::int32_t>(item) : 0;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "snapshot brief item id=" + std::to_string(itemId) + " worldMapId=" +
                std::to_string(firstId) + " logic=" + std::to_string(logic) +
                " source=" + std::to_string(source));
        if (itemId <= 0) return;
        const Method* process = r.TryMethod(aoiClass, "ProcessBriefItemCreateQueue", "System.Void");
        if (process != nullptr) r.Invoke(process, aoi);
        if (const Method* getItem = r.TryMethod(aoiClass, "GetAOIItem", "@ref",
                {"System.Int32"})) {
            auto probe = itemId;
            Object* itemObject = r.Invoke(getItem, aoi, {&probe});
            if (itemObject != nullptr) {
                Object* userData = r.Read<Object*>(itemObject, "m_UserData",
                    "Azur.Gameplay.Units.World.WorldInstanceCreationData");
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    std::string("planA userData=") + (userData ? "yes" : "no"));
                if (userData != nullptr) {
                    if (const Method* createWorld = r.TryMethod(kManager, "CreateWorldEntity",
                            "System.Int32",
                            {"Azur.Gameplay.Units.World.WorldInstanceCreationData",
                             "YooAsset.LoadPriority"}, true)) {
                        int priority = 0;
                        auto* boxed = r.Invoke(createWorld, nullptr, {&userData, &priority});
                        const int worldEntity = boxed ? r.Value<std::int32_t>(boxed) : 0;
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "planA CreateWorldEntity result=" + std::to_string(worldEntity));
                    }
                }
            }
        }
        const Method* create = r.TryMethod(aoiClass, "CreateEnemeyEntity", "System.Void",
            {"System.Int32"});
        if (create == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "snapshot create: CreateEnemeyEntity unavailable");
            return;
        }
        const Method* countMethod = r.TryMethod(kManager, "GetAllMonsters", kMonsterList, {}, true);
        const auto count = [&]() -> int {
            auto* list = countMethod ? r.Invoke(countMethod, nullptr) : nullptr;
            return list ? static_cast<int>(r.Items(list).size()) : -1;
        };
        const int before = count();
        int argument = itemId;
        r.Invoke(create, aoi, {&argument});
        const int after = count();
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "snapshot create item=" + std::to_string(itemId) + " monsters " +
                std::to_string(before) + " -> " + std::to_string(after));
        if (const Method* created = r.TryMethod(aoiClass, "IsEntityCreated", "System.Boolean",
                {"System.Int32"})) {
            auto probe = itemId;
            auto* boxed = r.Invoke(created, aoi, {&probe});
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("snapshot IsEntityCreated=") +
                    (boxed && r.Value<bool>(boxed) ? "true" : "false"));
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string("snapshot exception: ") + error.what());
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "snapshot exception");
    }
}

// Plan A: build CreateMonsterData from an exact field dump and ask the game to
// create the monster directly. Every offset comes from probe_CreateMonsterData.txt.
void SettleStruck(Context& c, Runtime& r, Clock::time_point now);
void TryPlanACreate(Context& c, Runtime& r, const WorldView& view, int scene, Clock::time_point now) {
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        const Method* getIds = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
            {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"}, false);
        const Method* getDynamic = r.TryMethod(mapClass, "GetDynamicData", "@ref",
            {"System.Int32"});
        if (getDynamic == nullptr)
            getDynamic = r.TryMethod(mapClass, "GetDynamicData",
                "Azur.Gameplay.Table.WorldMapObjCfgData", {"System.Int32"});
        if (getIds == nullptr || getDynamic == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("planA unavailable ids=") + (getIds ? "yes" : "no") +
                    " dynamic=" + (getDynamic ? "yes" : "no"));
            return;
        }
        int type{};
        try { type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", "FixedEnemies"); }
        catch (...) { return; }
        auto sceneArg = scene;
        auto typeArg = type;
        Object* list = r.Invoke(getIds, view.map, {&sceneArg, &typeArg});
        if (list == nullptr) { Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA no list"); return; }
        const auto items = r.Items(list);
        if (items.empty()) { Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA empty"); return; }
        auto id = r.Value<std::int32_t>(items[0]);
        c.planAObjectId = id;
        Object* cfg = r.Invoke(getDynamic, view.map, {&id});
        if (cfg == nullptr) { Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA no config"); return; }
        auto* cfgClass = r.Api().v1.il2cpp_object_get_class(cfg);
        int expandId = 0;
        int spawnerId = 0;
        int worldMapId = 0;
        int mapId = 0;
        Vector3 point{};
        if (auto* field = r.TryField(cfgClass, "worldMapId", "System.Int32"))
            worldMapId = r.Read<std::int32_t>(cfg, field);
        if (auto* field = r.TryField(cfgClass, "mapId", "System.Int32"))
            mapId = r.Read<std::int32_t>(cfg, field);
        if (auto* field = r.TryField(cfgClass, "expandId", "System.Int32"))
            expandId = r.Read<std::int32_t>(cfg, field);
        if (auto* field = r.TryField(cfgClass, "spawnerId", "System.Int32"))
            spawnerId = r.Read<std::int32_t>(cfg, field);
        if (auto* field = r.TryField(cfgClass, "pos", "UnityEngine.Vector3"))
            point = r.Read<Vector3>(cfg, field);
        c.planAPos = point;
        // The real row lives in TDWorldmapTable; its get_expandId() is the enemy config.
        try {
            auto* tableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
            const Method* getData = tableClass ? r.TryMethod(tableClass, "GetData",
                "Azur.Gameplay.Table.TDWorldmap",
                {"System.Int32", "System.Int32"}, true) : nullptr;
            if (getData == nullptr && tableClass)
                getData = r.TryMethod(tableClass, "GetData", "@ref",
                    {"System.Int32", "System.Int32"}, true);
            if (getData != nullptr) {
                for (int order = 0; order < 2 && expandId <= 0; ++order) {
                    int first = order == 0 ? scene : id;
                    int second = order == 0 ? id : scene;
                    Object* row = r.Invoke(getData, nullptr, {&first, &second});
                    if (row == nullptr) continue;
                    auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
                    int rowExpand = 0;
                    int rowSpawner = 0;
                    if (const Method* getter = r.TryMethod(rowClass, "get_expandId",
                            "System.Int32", {})) {
                        auto* boxed = r.Invoke(getter, row, {});
                        rowExpand = boxed ? r.Value<std::int32_t>(boxed) : 0;
                    }
                    if (const Method* getter = r.TryMethod(rowClass, "get_spawnerId",
                            "System.Int32", {})) {
                        auto* boxed = r.Invoke(getter, row, {});
                        rowSpawner = boxed ? r.Value<std::int32_t>(boxed) : 0;
                    }
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "planA table order=" + std::to_string(order) + " expand=" +
                            std::to_string(rowExpand) + " spawner=" +
                            std::to_string(rowSpawner));
                    if (rowExpand > 0) expandId = rowExpand;
                    if (rowSpawner > 0) spawnerId = rowSpawner;
                }
            }
        } catch (...) {}
        if (expandId <= 0) {
            if (const Method* remote = r.TryMethod(mapClass, "GetRemoteDynamicData", "@ref",
                    {"System.Int32", "System.Int32"})) {
                auto sceneArg2 = scene;
                auto idArg = id;
                Object* remoteCfg = r.Invoke(remote, view.map, {&sceneArg2, &idArg});
                if (remoteCfg != nullptr) {
                    auto* remoteClass = r.Api().v1.il2cpp_object_get_class(remoteCfg);
                    if (auto* field = r.TryField(remoteClass, "expandId", "System.Int32")) {
                        const int remoteExpand = r.Read<std::int32_t>(remoteCfg, field);
                        if (remoteExpand > 0) expandId = remoteExpand;
                    }
                    if (auto* field = r.TryField(remoteClass, "spawnerId", "System.Int32")) {
                        const int remoteSpawner = r.Read<std::int32_t>(remoteCfg, field);
                        if (remoteSpawner > 0) spawnerId = remoteSpawner;
                    }
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "planA remote expand=" + std::to_string(expandId) +
                            " spawner=" + std::to_string(spawnerId));
                }
            }
        }
        c.planAConfig = expandId;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "planA object=" + std::to_string(id) + " worldMap=" + std::to_string(worldMapId) +
                " map=" + std::to_string(mapId) + " expand=" + std::to_string(expandId) +
                " spawner=" + std::to_string(spawnerId));
        // Only when the table has no configID do we fall back to the AOI brief-item route.
        if (expandId <= 0) {
        if (auto* worldClass = r.Class(kWorldClass)) {
            const Method* getAoi = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
            Object* aoi = getAoi ? r.Invoke(getAoi) : nullptr;
            if (aoi != nullptr) {
                auto* aoiClass = r.Api().v1.il2cpp_object_get_class(aoi);
                const Method* brief = r.TryMethod(aoiClass, "CreateBriefItem", "System.Int32",
                    {"Lens.Gameplay.Modules.Azur.AOIBaseInfo",
                     "Lens.Gameplay.Modules.Azur.AOIWorldMapCreateData"});
                if (brief != nullptr) {
                    int logic = 0;
                    int source = 0;
                    try { logic = r.Enum("Lens.Gameplay.Modules.Azur.EAOILogicType", "Enemy"); } catch (...) {}
                    try { source = r.Enum("Lens.Gameplay.Modules.Azur.EAOIItemCreateSource", "WorldMap"); } catch (...) {}
                    std::array<std::uint8_t, 0x30> info{};
                    std::memcpy(info.data() + 4, &point, sizeof(point));
                    std::memcpy(info.data() + 16, &logic, sizeof(logic));
                    std::memcpy(info.data() + 20, &source, sizeof(source));
                    const float range = 50.f;
                    std::memcpy(info.data() + 28, &range, sizeof(range));
                    info[32] = 1;
                    info[33] = 1;
                    std::array<std::uint8_t, 0x10> createData{};
                    std::memcpy(createData.data(), &id, sizeof(id));
                    createData[4] = 1;
                    auto* boxed = r.Invoke(brief, aoi, {info.data(), createData.data()});
                    const int itemId = boxed ? r.Value<std::int32_t>(boxed) : 0;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "planA brief item=" + std::to_string(itemId));
                    if (itemId > 0) {
                        c.planAItemId = itemId;
                        c.planAItemPending = true;
                        c.planAItemAt = now + std::chrono::milliseconds(300);
                        c.planARetries = 0;
                c.planAEntityPending = false;
                c.planACreatedId = 0;
                c.planAEntityRetries = 0;
                        return;
                    }
                }
            }
        }
        }
        if (expandId <= 0) { Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA no config id"); return; }
        std::array<std::uint8_t, 0xB0> data{};
        std::memcpy(data.data() + 0, &expandId, sizeof(expandId));
        std::memcpy(data.data() + 4, &point, sizeof(point));
        const float one = 1.f;
        std::memcpy(data.data() + 16 + 12, &one, sizeof(one));  // Quaternion.w
        const int level = 1;
        std::memcpy(data.data() + 40, &level, sizeof(level));
        std::memcpy(data.data() + 48, &spawnerId, sizeof(spawnerId));
        data[113] = 1;  // isWorldMonster
        const Method* create = r.TryMethod(kManager, "PreCreateMonsterEntity", "System.Int32",
            {"Lens.Gameplay.Modules.BigWorld.EntityManager.CreateMonsterData",
             "System.Action<Lens.Gameplay.Modules.BigWorld.EntityHandle>",
             "Lens.Gameplay.Modules.BigWorld.ExternalManager.ELoadMode",
             "System.Action<Lens.Gameplay.Modules.BigWorld.MonsterData>",
             "YooAsset.LoadPriority"}, true);
        if (create == nullptr) { Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA method missing"); return; }
        const Method* countMethod = r.TryMethod(kManager, "GetAllMonsters", kMonsterList, {}, true);
        const auto count = [&]() -> int {
            auto* monsters = countMethod ? r.Invoke(countMethod, nullptr) : nullptr;
            return monsters ? static_cast<int>(r.Items(monsters).size()) : -1;
        };
        const int before = count();
        void* nullArg = nullptr;
        int loadMode = 1;  // ELoadMode.Sync
        int priority = 0;
        Object* result = r.Invoke(create, nullptr,
            {data.data(), &nullArg, &loadMode, &nullArg, &priority});
        const int created = result ? r.Value<std::int32_t>(result) : 0;
        const int after = count();
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "planA precreate result=" + std::to_string(created) + " monsters " +
                std::to_string(before) + " -> " + std::to_string(after));
        if (created > 0) {
            if (const Method* activate = r.TryMethod(kManager, "ActivatePreMonsterEntity",
                    "System.Void", {"System.Int32"}, true)) {
                int activateArg = created;
                r.Invoke(activate, nullptr, {&activateArg});
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA activate=" + std::to_string(created));
            }
            if (const Method* pump = r.TryMethod(kManager, "PreloadAndCreateEntity",
                    "System.Void", {}, true)) {
                r.Invoke(pump, nullptr);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA preload pump");
            }
            c.planACreatedId = created;
            c.planAEntityPending = true;
            c.planAEntityRetries = 0;
            c.planAEntityAt = now + std::chrono::milliseconds(500);
            return;
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string("planA exception: ") + error.what());
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA exception");
    }
}

void ReleaseHold(Context& c) {
    if (c.hold.id == 0) return;
    if (c.motion == nullptr || c.motion->release == nullptr) {
        c.hold = {};
        return;
    }
    const auto status = c.motion->release(c.motion->user, c.hold);
    if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND ||
        status.code == CABBIRD_STATUS_V1_UNAVAILABLE)
        c.hold = {};
}

CabbirdUnityPlayerSnapshotV1 ReadPlayer(const CabbirdUnityPlayerServiceV1* service) {
    CabbirdUnityPlayerSnapshotV1 value{sizeof(value)};
    if (service == nullptr || service->snapshot == nullptr) return value;
    if (!Succeeded(service->snapshot(service->user, &value))) value.flags = 0;
    return value;
}
bool PlayerValid(const CabbirdUnityPlayerSnapshotV1& value) {
    return (value.flags & CABBIRD_UNITY_PLAYER_V1_VALID) != 0 && value.entity_id != 0 &&
        std::isfinite(value.position[0]) && std::isfinite(value.position[1]) &&
        std::isfinite(value.position[2]);
}

bool IsTargetScene(int scene) {
    return std::find(kScenes.begin(), kScenes.end(), scene) != kScenes.end();
}
int SceneIndex(int scene) {
    for (std::size_t i = 0; i < kScenes.size(); ++i) if (kScenes[i] == scene) return static_cast<int>(i);
    return -1;
}
bool IsRouteSpecies(std::int32_t petId) {
    return std::find(kRouteSpecies.begin(), kRouteSpecies.end(), petId) != kRouteSpecies.end();
}
// The game's area of a world position. The quick route only keeps the area
// that owns most butterfly/bat stops (雾叶密林), which drops the exported
// points that sit in other regions of the same scene.
std::int32_t AreaAt(Runtime& r, Object* manager, int scene, double x, double y, double z) {
    if (manager == nullptr) return 0;
    try {
        auto* cls = r.Api().v1.il2cpp_object_get_class(manager);
        const Method* method = r.TryMethod(cls, "GetItemAreaIdWithPos", "System.Int32",
            {"System.Int32", "UnityEngine.Vector3"});
        if (method == nullptr) return 0;
        Vector3 position{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        auto id = scene;
        auto* boxed = r.Invoke(method, manager, {&id, &position});
        return boxed ? r.Value<std::int32_t>(boxed) : 0;
    } catch (...) {
        return 0;
    }
}
// GetItemAreaIdWithPos returns the smallest area. Walk TDWorldArea.mainArea
// up to the map-level area the exploration UI calls the main area.
std::int32_t MainArea(Runtime& r, std::int32_t area) {
    const auto isMain = [](std::int32_t id) {
        return (id >= 100001 && id <= 100005) || (id >= 101001 && id <= 101004);
    };
    for (int level = 0; level < 5 && area > 0; ++level) {
        if (isMain(area)) return area;
        try {
            auto* cls = r.Class("Azur.Gameplay.Table.TDWorldAreaTable");
            const Method* get = r.TryMethod(cls, "GetData", "@ref",
                {"System.Int32", "System.Boolean"}, true);
            if (get == nullptr) get = r.TryMethod(cls, "GetData", "@ref", {"System.Int32"}, true);
            if (get == nullptr) return area;
            std::int32_t id = area;
            bool errors = false;
            Object* row = nullptr;
            if (r.Api().v1.il2cpp_method_get_param_count(get) == 2)
                row = r.Invoke(get, nullptr, {&id, &errors});
            else
                row = r.Invoke(get, nullptr, {&id});
            if (row == nullptr) return area;
            std::int32_t main{};
            auto* field = r.TryField(r.Api().v1.il2cpp_object_get_class(row), "mainArea", "System.Int32");
            if (field != nullptr) {
                main = r.Read<std::int32_t>(row, field);
            } else if (const Method* getter = r.TryMethod(
                           r.Api().v1.il2cpp_object_get_class(row), "get_mainArea", "System.Int32")) {
                auto* boxed = r.Invoke(getter, row);
                if (boxed) main = r.Value<std::int32_t>(boxed);
            }
            if (main <= 0 || main == area) return area;
            area = main;
        } catch (...) {
            return area;
        }
    }
    return area;
}
// The maps the user selected. The quick route lives on 100 only, so it forces that map.
std::vector<int> SelectedScenes(const Settings& s) {
    std::vector<int> scenes;
    if (s.routeMode == 1) {
        scenes.push_back(100);
        return scenes;
    }
    if (s.map100 != 0) scenes.push_back(100);
    if (s.map101 != 0) scenes.push_back(101);
    return scenes;
}
bool SelectedScene(const Settings& s, int scene) {
    const auto scenes = SelectedScenes(s);
    return std::find(scenes.begin(), scenes.end(), scene) != scenes.end();
}
bool Enabled(const Settings& s, Category category) {
    switch (category) {
        case Category::Ordinary: return s.ordinary != 0;
        case Category::Elite: return s.elite != 0;
        case Category::Boss: return s.boss != 0;
        case Category::Weekly: return s.weekly != 0;
        default: return false;
    }
}
double RoundCycleSeconds(const Settings& s) {
    if (s.ordinary != 0) return static_cast<double>(s.respawnWait);
    return 60.0;
}
bool Wanted(const Context& c, Access& access, const EntityInfo& info, const Settings& s) {
    (void)access;
    if (info.category == Category::Protected) return false;
    if (info.petId <= 0 && info.category == Category::Ordinary) return false;
    if (info.variant) return false;
    // A wild Kibo whose rarity could not be read must not be hit: the
    // protection check failed, it did not pass. Boss entities carry a different
    // data shape, so they are not gated here; their variant check still applies
    // whenever the fields are readable.
    if (!info.rarityReadable &&
        (info.category == Category::Ordinary || info.category == Category::Elite))
        return false;
    // A rare species is a special Kibo even when it carries no variant flag.
    // Boss/elite routes are explicit user choices and are not gated here.
    if (info.rareSpecies && info.category == Category::Ordinary) return false;
    // The quick route only passes butterfly/bat spawns, so nothing but ordinary
    // Kibo can be there; it always kills them and exposes no boss switches.
    if (s.routeMode == 1) return info.category == Category::Ordinary;
    if (kLegacyOrdinarySweep && c.stageOrdinary) {
        // 0.4.9 ordinary-stage target policy: the stage kill set follows the
        // switches exactly. With the small-boss switch off, wild Elites are
        // route positions only, never damage targets. The later 0.25.0 policy
        // that always included wild Elites in the ordinary stage is retained
        // only in the experimental path below.
        return Enabled(s, info.category);
    }
    if (c.stageOrdinary) {
        // Ordinary stage also kills wild same-name small bosses, regardless of
        // the elite switch. Daily/weekly bosses never count here.
        if (info.category == Category::Ordinary) return s.ordinary != 0;
        if (info.category == Category::Elite) return true;
        return false;
    }
    // The boss/elite/weekly split is the plugin's boss_categories.json, not the
    // game's EMonsterType (500024 is Elite in the table but Normal in game).
    return Enabled(s, info.category);
}

bool BossPetMatch(const Context& c, const EntityInfo& info) {
    if (!c.visitBoss || c.route.empty()) return false;
    if (info.category == Category::Protected) return false;
    // Special variants (flash / colorful / SpecialTypeParam) are never valid
    // boss, elite or weekly targets. The ordinary route filters them in Wanted;
    // this shared boss path must apply the same rule.
    if (info.variant) return false;
    if (!info.rarityReadable &&
        (info.category == Category::Ordinary || info.category == Category::Elite))
        return false;
    const Visit& visit = c.route[c.cursor];
    if (visit.anyBoss) return info.category == Category::Boss;
    const int routePet = visit.petId;
    if (routePet > 0 && info.petId == routePet) return true;
    return false;
}

bool TargetWanted(const Context& c, Access& access, const EntityInfo& info,
                  const Settings& s) {
    if (c.visitBoss) return BossPetMatch(c, info);
    return Wanted(c, access, info, s);
}

// 环影猴 (500131) 的第一段 seed 已经取第二次传送点。用户要求该点不要再做
// 第二次 refine 传送，因此两条 boss refine 路径都跳过它。
bool SkipBossRefine(const Context& c) {
    return c.visitBoss && c.cursor < c.route.size() &&
        c.route[c.cursor].petId == 500131;
}

struct BossCenterSeed {
    int scene;
    int petId;
    double x, y, z;
};

// Observed "on the boss face" centers from successful live runs. These are
// only the first teleport target; the kill-phase refine still corrects any
// drift for moving bosses.
constexpr BossCenterSeed kBossCenterSeeds[] = {
    {100, 500370, 425.630005, 100.939713, -471.770020},  // 音霸蛙 (0.24.0 second smallboss last refine)
    {100, 500820, -502.531982, 139.339294, 158.629669},  // 雷雷云 (0.24.0 second smallboss last refine)
    {100, 500024, -262.773651, 170.353195, -729.945007}, // 菜鸡 (0.24.0 second smallboss last refine)
    {100, 500367, 205.064072, 177.421875, -610.947327},  // 晶晶萤 (0.24.0 second smallboss last refine)
    {100, 500933, -645.225464, 119.647911, -256.766296}, // 黄羽阿尔比 (0.24.0 second smallboss last refine)
    {100, 500053, 309.551880, 103.668152, -139.805389},  // 钻山蜥 (0.24.0 second smallboss last refine)
    {100, 500140, 618.200012, 193.212204, -141.537994},  // 炎晶甲 (0.24.0 second smallboss last refine; unchanged)
    {100, 500212, 425.127502, 304.490540, 331.438080},   // 火岩卫 (0.24.0 second smallboss last refine)
    {100, 500213, -300.532990, 110.747742, 581.020813},  // 菇噜噜 (0.24.0 second smallboss last refine)
    {100, 500068, -91.907013, 125.235146, 821.203552},   // 星鳐 (0.24.0 second smallboss: no refine; unchanged)
    {100, 500185, -301.519989, 157.442993, 167.339996},  // 森彩灵蝶 (0.23.6 second teleport target; same as first target)
    {100, 500360, -700.000000, 101.580620, 196.000000},  // 怯影之翼 (0.23.5 full test first target)
    {101, 500816, -142.053391, 265.593231, 1314.670044}, // 暗夜守望者 (0.24.0 second smallboss last refine)
    {101, 500131, -358.579803, 338.684357, 479.428833},  // 环影猴 (0.24.1 second teleport point; 0.24.2 refine disabled)
    {101, 500295, 303.064087, 241.357239, 1477.768311},  // 猎燃狂鲨 (0.24.0 second smallboss last refine)
    {101, 500187, 19.610001, 257.334167, 308.779999},    // 蓝羽西格尼 (0.24.0 second smallboss last refine; unchanged)
    {101, 500601, 649.750793, 233.391663, 870.622986},   // 羊面悍狼 (0.24.0 second smallboss last refine)
    {101, 500256, 891.929016, 172.563156, 1251.090576},  // 利牙虎 (0.24.0 second smallboss last refine)
    {101, 500209, -312.970001, 223.320251, -200.250000}, // 森境鹿 (0.24.0 second smallboss last refine; unchanged)
    {101, 500715, 508.529999, 225.038864, -146.100006},  // 蓝晶刺 (not in second smallboss route; unchanged)
    {101, 500814, 551.700012, 232.709991, 115.099998},  // 炎鬃霸主 (0.23.7 second teleport target; same as first target)
    {101, 500537, 346.876190, 209.735840, 431.594757},  // 柯瑞夏 (0.24.8 weekly last refine)
    {101, 500364, 1339.641602, 171.327118, 1420.748657}, // 阿玛尔蒂亚 (0.24.8 weekly last refine)
    {100, 500231, -154.110001, 103.612999, -326.540009}, // 铁鬃霸主 (0.23.5 full test first target)
    {100, 500042, 92.285995, 133.337997, -477.743011},   // 角斗蜥 (0.23.6 second teleport target)
};

const BossCenterSeed* FindBossCenterSeed(int scene, int petId) {
    for (const auto& seed : kBossCenterSeeds)
        if (seed.scene == scene && seed.petId == petId) return &seed;
    return nullptr;
}

struct ExtraBossSeed {
    int scene;
    int spawner;
    double x, y, z;
};

// Unknown-species bosses (巨刺凶鸟) have no petId; their stops are keyed by the
// FixedEnemies spawner. The values are the first boss target positions observed
// by the plugin; the kill-phase refine still tracks movement.
constexpr ExtraBossSeed kExtraBossSeeds[] = {
    {100, 99013, 207.199997, 275.309998, 168.600006}, // 巨刺凶鸟 (0.23.5 full test first target)
};

const ExtraBossSeed* FindExtraBossSeed(int scene, int spawner) {
    for (const auto& seed : kExtraBossSeeds)
        if (seed.scene == scene && seed.spawner == spawner) return &seed;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Route building
// ---------------------------------------------------------------------------

struct Group {
    int scene{};
    double x{}, y{}, z{};
    int mask{};
};

void AddGroup(std::vector<Group>& groups, int scene, double x, double y, double z, Category category) {
    const int bit = 1 << static_cast<int>(category);
    for (auto& group : groups) {
        if (group.scene != scene) continue;
        const double dx = group.x - x, dz = group.z - z;
        if (dx * dx + dz * dz <= 16.0) {
            group.mask |= bit;
            return;
        }
    }
    groups.push_back(Group{scene, x, y, z, bit});
}

bool NearBossPoint(const Context& c, int scene, double x, double z) {
    for (const auto& point : c.points) {
        if (point.scene != scene || point.kind != 'b') continue;
        const double dx = point.x - x, dz = point.z - z;
        if (dx * dx + dz * dz <= 81.0) return true;
    }
    return false;
}

std::vector<Group> CollectGroups(Context& c, int scene, const Settings& s) {
    std::vector<Group> groups;
    const bool runtimeUsable = c.runtimeOk && c.runtimeScenePets >= 20;
    if (runtimeUsable) {
        for (const auto& pet : c.runtimePets) {
            if (pet.mapId != 0 && pet.mapId != scene) continue;
            if (!pet.hasPosition || pet.petId <= 0 || pet.specialType != 0) continue;
            const auto category = c.bossTable.Of(pet.petId);
            if (c.stageOrdinary) {
                // Ordinary stage: normal Kibo plus wild same-name small-boss
                // mobs, but never the challenge boss at a catalog b point.
                if (category != Category::Ordinary && category != Category::Elite) continue;
                if (category == Category::Elite &&
                    NearBossPoint(c, scene, pet.x, pet.z))
                    continue;
                if (category == Category::Ordinary && !Enabled(s, category)) continue;
                AddGroup(groups, scene, pet.x, pet.y, pet.z, Category::Ordinary);
                continue;
            }
            if (category == Category::Protected || !Enabled(s, category)) continue;
            AddGroup(groups, scene, pet.x, pet.y, pet.z, category);
        }
        c.lastSource = 1;
    }
    if (groups.empty()) {
        for (const auto& point : c.points) {
            if (point.scene != scene) continue;
            // Full route: fixed spawn points and boss spawn points only. The
            // wild roaming rows are unreliable origins and are dropped.
            if (point.kind != 'f' && point.kind != 'b') continue;
            const auto category = c.bossTable.Of(point.petId);
            if (c.stageOrdinary) {
                // Do not include challenge b points in the ordinary stage.
                if (point.kind != 'f') continue;
                if (category == Category::Protected) continue;
                if (category == Category::Ordinary) {
                    if (!Enabled(s, category)) continue;
                    AddGroup(groups, scene, point.x, point.y, point.z,
                        Category::Ordinary);
                } else if (category == Category::Elite) {
                    // Same-name wild small boss: ordinary target, even when
                    // the elite switch is off, and no independent boss visit.
                    AddGroup(groups, scene, point.x, point.y, point.z,
                        Category::Ordinary);
                }
                continue;
            }
            if (category == Category::Protected || !Enabled(s, category)) continue;
            AddGroup(groups, scene, point.x, point.y, point.z, category);
        }
        c.lastSource = 0;
    }
    return groups;
}

struct DistanceOrder {
    double distance{};
    Visit visit;
};

std::vector<Visit> ClusterRoute(const std::vector<Group>& groups, int scene, double radius,
                                const CabbirdUnityPlayerSnapshotV1& player) {
    struct Cluster {
        double sx{}, sy{}, sz{};
        int count{};
        int mask{};
    };
    // Boss spawns are never merged into a cluster: the encounter is triggered by
    // standing at the spawn, so they need their own precise visit.
    std::vector<Group> bossGroups;
    std::vector<Group> normalGroups;
    for (const auto& group : groups) {
        if ((group.mask & kBossBits) != 0) bossGroups.push_back(group);
        else normalGroups.push_back(group);
    }
    std::vector<Cluster> clusters;
    const double radiusSquared = radius * radius;
    for (const auto& group : normalGroups) {
        Cluster* best{};
        double bestDistance = radiusSquared;
        for (auto& cluster : clusters) {
            const double cx = cluster.sx / cluster.count;
            const double cz = cluster.sz / cluster.count;
            const double dx = cx - group.x, dz = cz - group.z;
            const double distance = dx * dx + dz * dz;
            if (distance <= bestDistance) {
                bestDistance = distance;
                best = &cluster;
            }
        }
        if (best == nullptr) {
            clusters.push_back(Cluster{group.x, group.y, group.z, 1, group.mask});
        } else {
            best->sx += group.x;
            best->sy += group.y;
            best->sz += group.z;
            best->count += 1;
            best->mask |= group.mask;
        }
    }
    std::vector<Visit> clustersRoute, loneRoute;
    for (const auto& cluster : clusters) {
        Visit visit;
        visit.scene = scene;
        visit.x = cluster.sx / cluster.count;
        visit.y = cluster.sy / cluster.count;
        visit.z = cluster.sz / cluster.count;
        visit.groups = cluster.count;
        visit.boss = (cluster.mask & kEncounterBits) != 0;
        visit.stage = cluster.count >= 2 ? Stage::Cluster : Stage::Lone;
        if (cluster.count >= 2) clustersRoute.push_back(visit);
        else loneRoute.push_back(visit);
    }
    for (const auto& group : bossGroups) {
        Visit visit;
        visit.scene = scene;
        visit.x = group.x;
        visit.y = group.y;
        visit.z = group.z;
        visit.groups = 1;
        visit.boss = true;
        visit.stage = Stage::Lone;
        loneRoute.push_back(visit);
    }
    const auto distanceOf = [&](const Visit& visit) {
        const double dx = player.position[0] - visit.x;
        const double dy = player.position[1] - visit.y;
        const double dz = player.position[2] - visit.z;
        return dx * dx + dy * dy + dz * dz;
    };
    const auto sortByPlayer = [&](std::vector<Visit>& route) {
        std::sort(route.begin(), route.end(),
            [&](const Visit& a, const Visit& b) { return distanceOf(a) < distanceOf(b); });
    };
    sortByPlayer(clustersRoute);
    sortByPlayer(loneRoute);
    std::vector<Visit> result = std::move(clustersRoute);
    result.insert(result.end(), loneRoute.begin(), loneRoute.end());
    // The visited positions are kept for diagnostics.
    return result;
}

// The quick route: only butterfly/bat spawn points, nearest first.
std::vector<Visit> RouteModeRoute(Context& c, Runtime& runtime, const Settings& s,
                                  const CabbirdUnityPlayerSnapshotV1& player) {
    (void)s;
    std::vector<Visit> route;
    for (const auto& point : c.points) {
        if (point.scene != 100) continue;
        if (!IsRouteSpecies(point.petId)) continue;
        // Only the fixed enemy spawns are reliable: the wild rows are roaming
        // origins, and several of them have no butterfly/bat when the player
        // arrives there.
        if (point.kind != 'f') continue;
        bool duplicate = false;
        for (const auto& visit : route) {
            const double dx = visit.x - point.x, dz = visit.z - point.z;
            if (dx * dx + dz * dz <= 100.0) { duplicate = true; break; }
        }
        if (duplicate) continue;
        Visit visit;
        visit.scene = point.scene;
        visit.x = point.x;
        visit.y = point.y;
        visit.z = point.z;
        visit.groups = 1;
        visit.stage = Stage::Route;
        route.push_back(visit);
    }
    // Keep only the area that owns most of these stops: the exported table has
    // a handful of butterfly/bat rows in other regions of scene 100 where the
    // user observes none of the six species.
    WorldView view;
    std::string detail;
    std::int32_t dominantArea{};
    if (!route.empty() && OpenWorld(runtime, view, detail)) {
        std::map<std::int32_t, int> counts;
        for (const auto& visit : route) {
            const auto area = MainArea(runtime,
                AreaAt(runtime, view.worldManager, visit.scene, visit.x, visit.y, visit.z));
            if (area > 0) ++counts[area];
        }
        int best{};
        for (const auto& [area, count] : counts) {
            if (count > best) { best = count; dominantArea = area; }
        }
        if (dominantArea > 0) {
            const auto before = route.size();
            std::vector<Visit> filtered;
            for (const auto& visit : route) {
                const auto area = MainArea(runtime,
                    AreaAt(runtime, view.worldManager, visit.scene, visit.x, visit.y, visit.z));
                if (area == dominantArea) filtered.push_back(visit);
            }
            if (!filtered.empty()) route = std::move(filtered);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "route area filter: area=" + std::to_string(dominantArea) + " kept=" +
                    std::to_string(route.size()) + "/" + std::to_string(before));
        }
    }
    std::sort(route.begin(), route.end(), [&](const Visit& a, const Visit& b) {
        const double ax = player.position[0] - a.x, ay = player.position[1] - a.y,
                     az = player.position[2] - a.z;
        const double bx = player.position[0] - b.x, by = player.position[1] - b.y,
                     bz = player.position[2] - b.z;
        return ax * ax + ay * ay + az * az < bx * bx + by * by + bz * bz;
    });
    return route;
}

// Filter one server-active fixed/random enemy object against the ordinary
// stage's target rules. MapStore.m_specialPets only lists rare field pets and
// is empty in current runs; the whole-map FixedEnemies/RandomEnemies objects
// plus GetServerData are the actual server-synchronized source.
int ReadEnemyPetId(Runtime& r, int enemyConfig);

bool SnapshotTargetAllowed(Context& c, Runtime& r, int scene, int objectId,
                           const Vector3& point) {
    if (!c.stageOrdinary) return true;
    if (NearBossPoint(c, scene, point.x, point.z)) return false;
    try {
        auto* tableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
        const Method* getRow = tableClass
            ? r.TryMethod(tableClass, "GetData", "Azur.Gameplay.Table.TDWorldmap",
                {"System.Int32", "System.Int32"}, true)
            : nullptr;
        if (getRow != nullptr) {
            int idArg = objectId;
            int sceneArg = scene;
            auto* row = r.Invoke(getRow, nullptr, {&idArg, &sceneArg});
            if (row != nullptr) {
                auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
                if (const Method* getExpand = r.TryMethod(rowClass, "get_expandId",
                        "System.Int32")) {
                    auto* boxed = r.Invoke(getExpand, row);
                    if (boxed != nullptr) {
                        const int petId = ReadEnemyPetId(
                            r, r.Value<std::int32_t>(boxed));
                        if (petId > 0) {
                            const Category category = c.bossTable.Of(petId);
                            if (category == Category::Protected ||
                                category == Category::Boss ||
                                category == Category::Weekly)
                                return false;
                            if (category == Category::Elite) return true;
                        }
                    }
                }
            }
        }
    } catch (...) {}
    // Unknown data is kept; only known non-ordinary categories are excluded.
    return true;
}

// ---------------------------------------------------------------------------
// Teleport and map transfer
// ---------------------------------------------------------------------------

void NextVisit(Context& c, Runtime& runtime, const Settings& s,
               const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now);
bool UpdateAoiRouteAfterVisit(Context& c, Runtime& runtime, const Settings& s);
int CountRemainingCandidateGroups(Context& c, Runtime& runtime);
bool BuildAoiSupplementCenter(Context& c, Runtime& runtime, Visit& visit,
                              int& aliveGroups, int& aliveUnits);
void RestorePresenceScan(Context& c, Runtime& runtime);

void StartTravel(Context& c, const Visit& visit, const CabbirdUnityPlayerSnapshotV1& player,
                 Clock::time_point now) {
    if (c.motion != nullptr && c.motion->acquire != nullptr && c.hold.id == 0) {
        CabbirdUnityPlayerMotionRequestV1 request{sizeof(request)};
        request.entity_id = player.entity_id;
        request.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
        CabbirdGenerationHandleV1 handle{};
        if (Succeeded(c.motion->acquire(c.motion->user, &request, &handle))) c.hold = handle;
    }
    CabbirdUnityPlayerWriteResultV1 before{sizeof(before)};
    c.travel.baseline = Succeeded(c.teleport->state(c.teleport->user, &before))
        ? before.request_sequence : 0;
    c.travel.entity = player.entity_id;
    c.travel.target[0] = visit.x;
    c.travel.target[1] = visit.y;
    c.travel.target[2] = visit.z;
    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
    request.entity_id = player.entity_id;
    request.position[0] = c.travel.target[0];
    request.position[1] = c.travel.target[1];
    request.position[2] = c.travel.target[2];
    if (!Succeeded(c.teleport->teleport(c.teleport->user, &request))) {
        c.travel.active = false;
        c.current = "teleport rejected";
        return;
    }
    c.travel.active = true;
    c.travel.deadline = now + std::chrono::seconds(6);
    c.current = "scene " + std::to_string(visit.scene) + " spot " +
        std::to_string(c.cursor + 1) + "/" + std::to_string(c.route.size());
}

// 0 = pending, 1 = arrived, -1 = failed.
int PollTravel(Context& c, Clock::time_point now) {
    CabbirdUnityPlayerWriteResultV1 state{sizeof(state)};
    if (c.teleport != nullptr && c.teleport->state != nullptr &&
        Succeeded(c.teleport->state(c.teleport->user, &state)) &&
        state.request_sequence != c.travel.baseline && state.entity_id == c.travel.entity) {
        // The game may adjust the landing point (ground snap, server
        // correction), so the result code decides, not the exact position.
        if (state.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) return 1;
        if (state.result_code > CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) return -1;
    }
    if (now >= c.travel.deadline) return -1;
    return 0;
}

bool RequestSceneTransfer(Runtime& r, int scene) {
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* proxyGetter = r.TryMethod(worldClass, "get_proxyCenter", "@ref", {}, true);
        if (!proxyGetter) return false;
        Object* proxy = r.Invoke(proxyGetter);
        if (!proxy) return false;
        auto* birthClass = r.Class("Azur.Gameplay.Table.TDWorldBorthposTable");
        const Method* birth = r.TryMethod(birthClass, "QueryCityBirthPos", "System.Boolean",
            {"System.Int32", "System.Int32&"}, true);
        if (!birth) return false;
        std::int32_t pointId{};
        auto worldId = scene;
        auto* found = r.Invoke(birth, nullptr, {&worldId, &pointId});
        if (!found || !r.Value<bool>(found) || pointId == 0) return false;
        auto* proxyClass = r.Api().v1.il2cpp_object_get_class(proxy);
        const Method* transfer = r.TryMethod(proxyClass, "RequestTransfer", "System.Void",
            {"System.Int32", "System.Int32", "Azur.Gameplay.World.Proxy.ETranslateLoadingType",
             "System.Boolean", "System.Boolean", "System.Int32", "System.Int32",
             "Azur.Gameplay.Core.Net.OnNetMsgCallback"});
        if (!transfer) return false;
        std::int32_t loading{};
        std::int32_t task{};
        std::int32_t node{};
        bool stuck{};
        bool keepPlayable{};
        r.Invoke(transfer, proxy,
            {&worldId, &pointId, &loading, &stuck, &keepPlayable, &task, &node, nullptr});
        return true;
    } catch (...) {
        return false;
    }
}

void BeginSwitch(Context& c, int scene, Clock::time_point now) {
    c.switching = SwitchState{};
    c.switching.active = true;
    c.switching.target = scene;
    c.switching.deadline = now + std::chrono::seconds(90);
    c.phase = Phase::Switch;
}

void FinishScene(Context& c, Runtime& runtime, const Settings& s, Clock::time_point now);
bool SceneBossCountsRemaining(Context& c, Runtime& r, const Settings& s, int scene);
void StartStage(Context& c, Runtime& runtime, const Settings& s,
                const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now,
                int scene, int stage);
void AdvanceStage(Context& c, Runtime& runtime, const Settings& s,
                  const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now);
bool BeginOrdinaryRestore(Context& c, Runtime& runtime,
                          const CabbirdUnityPlayerSnapshotV1& player,
                          Clock::time_point now);
std::string SceneName(Context& c, int scene);
void SettleStruck(Context& c, Runtime& runtime, Clock::time_point now);
bool EntityDead(Runtime& r, std::int32_t id);
int AliveStateOf(Runtime& r, std::int32_t id);

void RefreshRuntimePets(Context& c, Runtime& runtime) {
    WorldView view;
    std::string detail;
    if (!OpenWorld(runtime, view, detail)) return;
    std::vector<RuntimePet> pets;
    if (!ReadRuntimePetList(runtime, view, pets, detail)) return;
    c.runtimePets = std::move(pets);
    c.runtimeOk = true;
    c.runtimeDetail = detail;
    const int scene = CurrentScene(runtime, view);
    c.runtimeScenePets = 0;
    for (const auto& pet : c.runtimePets)
        if ((pet.mapId == 0 || pet.mapId == scene) && pet.hasPosition) ++c.runtimeScenePets;
}

bool StartCurrent(Context& c, const Settings& s, const CabbirdUnityPlayerSnapshotV1& player,
                  Clock::time_point now) {
    if (s.planATestOnly != 0) return false;
    c.interactTried = false;
    c.presenceDone = false;
    c.bossRefined = false;
    c.visitAoi = false;
    c.aoiTargetLogged = false;
    c.bossTargetLogged = false;
    c.storyPlaying = false;
    c.lastStoryState.clear();
    c.storyProbeAt = {};
    c.bossFieldProbeAt = {};
    c.storyManagerSkipTried = 0;
    c.storyPageId = 0;
    c.storyPageReady = false;
    c.storyPageCanSkip = false;
    c.storySuppressArmed.store(false, std::memory_order_release);
    c.storySuppressUntilMs.store(0, std::memory_order_release);
    c.storySuppressAttemptedId.store(0, std::memory_order_release);
    c.storySuppressedId.store(0, std::memory_order_release);
    c.storySuppressFailedLoggedId = 0;
    while (c.cursor < c.route.size()) {
        // Ordinary visits move only the AOI window. This is the established
        // design: the player stays put, the enlarged AOI window streams the
        // remote enemies, and the damage pipeline handles them. Boss visits
        // still teleport because their server presence and challenge trigger
        // need the controlled character at the boss point.
        if (s.aoiScan != 0 && !c.route[c.cursor].boss) {
            // An AOI scan never starts or carries a player teleport. Drop a
            // stale hold/travel state left by the previous point or mode.
            c.travel.active = false;
            ReleaseHold(c);
            c.aoiPending = true;
            c.phase = Phase::Travel;
            return true;
        }
        StartTravel(c, c.route[c.cursor], player, now);
        if (c.travel.active) {
            c.phase = Phase::Travel;
            return true;
        }
        c.sweepPositions.push_back({c.route[c.cursor].x, c.route[c.cursor].y, c.route[c.cursor].z});
        c.groupsDone += c.route[c.cursor].groups;
        ++c.cursor;
    }
    return false;
}

void RouteExhausted(Context& c, Runtime& runtime, const Settings& s,
                    const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    if (s.routeMode != 0) {
        c.route.clear();
        c.cursor = 0;
        FinishScene(c, runtime, s, now);
        return;
    }
    if (c.mapStage == 0 && s.ordinary != 0) {
        // The ordinary pass is covered by the planned AOI centers. Do not read
        // the static object list again and turn every still-active object into
        // another teleport point: after the live entities are killed the map's
        // server "active" flags can remain set, and that second pass only walks
        // empty coordinates.
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "ordinary static sweep finished; no live-group replan");
        if (s.aoiScan != 0)
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI sweep summary scene=" + std::to_string(c.routeScene) +
                    " plannedRadius=" + std::to_string(c.aoiPlannedCoverage) +
                    " measuredMaxRadius=" + std::to_string(c.aoiMeasuredCoverage));
    }
    c.route.clear();
    c.cursor = 0;
    AdvanceStage(c, runtime, s, player, now);
}

void NextVisit(Context& c, Runtime& runtime, const Settings& s,
               const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    bool routeRewritten = false;
    // Ordinary full-map AOI sweep: the route is fixed from the whole-map
    // static positions. Do not rebuild it from live groups here; a lingering
    // boss target used to make the first two centres alternate and starve the
    // remaining centres.
    c.travel.active = false;
    RestorePresenceScan(c, runtime);
    c.presenceTargetValid.store(false);
    c.advanceNow.store(false);
    c.bossRefined = false;
    c.interactTried = false;
    c.aoiTargetValid = false;
    c.visitAoi = false;
    c.visitTargetPeak = 0;
    c.killNoProgressRounds = 0;
    c.aoiVisitGroups = 0;
    c.aoiVisitUnits = 0;
    c.aoiVisitMatched = 0;
    c.aoiVisitFarthest = 0.0;
    c.aoiVisitGroupsValid = false;
    c.aoiTargetLogged = false;
    c.bossTargetLogged = false;
    c.storyPlaying = false;
    c.lastStoryState.clear();
    c.storyProbeAt = {};
    c.bossFieldProbeAt = {};
    c.storyManagerSkipTried = 0;
    c.storyPageId = 0;
    c.storyPageReady = false;
    c.storyPageCanSkip = false;
    c.storySuppressArmed.store(false, std::memory_order_release);
    c.storySuppressUntilMs.store(0, std::memory_order_release);
    c.storySuppressAttemptedId.store(0, std::memory_order_release);
    c.storySuppressedId.store(0, std::memory_order_release);
    c.storySuppressFailedLoggedId = 0;
    ReleaseHold(c);
    SettleStruck(c, runtime, now);
    const auto visitKills = c.kills.load(std::memory_order_relaxed) - c.visitKillsStart;
    const auto visitBossKills =
        c.bossKills.load(std::memory_order_relaxed) - c.visitBossKillsStart;
    if (visitKills > 0) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "spot kills +" + std::to_string(visitKills) + " butterfly=" +
                std::to_string(c.butterflyKills.load(std::memory_order_relaxed)) + " bat=" +
                std::to_string(c.batKills.load(std::memory_order_relaxed)) + " other=" +
                std::to_string(c.otherKills.load(std::memory_order_relaxed)) + " total=" +
                std::to_string(c.kills.load(std::memory_order_relaxed)));
    }
    if (visitBossKills > 0) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "spot boss kills +" + std::to_string(visitBossKills) + " total=" +
                std::to_string(c.bossKills.load(std::memory_order_relaxed)));
    }
    if (!c.struck.empty()) {
        int stillAlive = 0;
        int gone = 0;
        for (const auto& [id, struck] : c.struck) {
            const int state = AliveStateOf(runtime, id);
            if (state < 0) ++gone;
            else if (state == struck.state) ++stillAlive;
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "spot end still-alive=" + std::to_string(stillAlive) + " gone=" +
                std::to_string(gone));
    }
    {
        // Species killed at this spot plus the filter reasons, so a protection
        // skip can be read without a debugger.
        std::string pets;
        for (const auto& slot : c.petKills) {
            const auto pet = slot.pet.load(std::memory_order_relaxed);
            const auto count = slot.count.load(std::memory_order_relaxed);
            if (pet <= 0 || count <= 0) continue;
            pets += " " + std::to_string(pet) + "x" + std::to_string(count);
        }
        const auto overflow = c.petKillOverflow.load(std::memory_order_relaxed);
        const auto variant = c.filterVariant.load(std::memory_order_relaxed);
        const auto protectedPets = c.filterProtected.load(std::memory_order_relaxed);
        const auto unreadable = c.filterUnreadable.load(std::memory_order_relaxed);
        const auto switched = c.filterSwitch.load(std::memory_order_relaxed);
        if (!pets.empty() || overflow > 0 || variant > 0 || protectedPets > 0 ||
            unreadable > 0 || switched > 0) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "spot pets" + pets + (overflow > 0 ? " overflow=" + std::to_string(overflow) : "") +
                    " filtered variant=" + std::to_string(c.variantSkippedIds.size()) +
                    " rounds=" + std::to_string(variant) +
                    " protected=" + std::to_string(protectedPets) +
                    " unreadable=" + std::to_string(unreadable) +
                    " switch=" + std::to_string(switched) +
                    " settle=" + std::to_string(c.settleSkipped));
        }
        for (auto& slot : c.petKills) {
            slot.pet.store(0, std::memory_order_relaxed);
            slot.count.store(0, std::memory_order_relaxed);
        }
        c.petKillOverflow.store(0, std::memory_order_relaxed);
        c.filterVariant.store(0, std::memory_order_relaxed);
        c.filterProtected.store(0, std::memory_order_relaxed);
        c.filterUnreadable.store(0, std::memory_order_relaxed);
        c.filterSwitch.store(0, std::memory_order_relaxed);
        c.variantSkippedIds.clear();
        c.settleSkipped = 0;
        c.firstSeen.clear();
        c.seenVariant.clear();
    }
    c.struck.clear();
    c.killedIds.clear();
    c.killedUuids.clear();
    if (!routeRewritten && c.cursor < c.route.size()) {
        c.sweepPositions.push_back({c.route[c.cursor].x, c.route[c.cursor].y, c.route[c.cursor].z});
        c.groupsDone += c.route[c.cursor].groups;
        ++c.cursor;
    }
    if (!kLegacyOrdinarySweep && c.stageOrdinary && s.aoiScan != 0 && s.routeMode == 0 &&
        !c.route.empty() &&
        c.cursor >= c.route.size()) {
        constexpr int kMaxSupplementCenters = 45;
        constexpr int kMaxZeroProgress = 3;
        if (c.aoiSupplementActive) {
            const Visit last = c.route.front();
            c.aoiSupplementActive = false;
            if (visitKills == 0) {
                ++c.aoiSupplementZero;
                c.aoiSupplementSkipped.push_back({last.x, last.z});
            } else {
                c.aoiSupplementZero = 0;
            }
            const int remaining = CountRemainingCandidateGroups(c, runtime);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI supplement visit center=" + std::to_string(last.x) + "," +
                    std::to_string(last.z) + " kills=" + std::to_string(visitKills) +
                    " remainingCandidateGroups=" + std::to_string(remaining) +
                    " zero=" + std::to_string(c.aoiSupplementZero) +
                    " centers=" + std::to_string(c.aoiSupplementCenters));
            const bool stop = remaining == 0 ||
                c.aoiSupplementZero >= kMaxZeroProgress ||
                c.aoiSupplementCenters >= kMaxSupplementCenters;
            if (!stop) {
                Visit next;
                int aliveGroups = 0;
                int aliveUnits = 0;
                if (BuildAoiSupplementCenter(c, runtime, next, aliveGroups, aliveUnits)) {
                    c.route.assign(1, next);
                    c.cursor = 0;
                    c.aoiSupplementActive = true;
                    ++c.aoiSupplementCenters;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "AOI supplement center=" + std::to_string(c.aoiSupplementCenters) +
                            " scene=" + std::to_string(c.routeScene) +
                            " x=" + std::to_string(next.x) +
                            " z=" + std::to_string(next.z) +
                            " aliveGroups=" + std::to_string(aliveGroups) +
                            " aliveUnits=" + std::to_string(aliveUnits));
                } else {
                    c.route.clear();
                    c.cursor = 0;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "AOI supplement finished scene=" + std::to_string(c.routeScene) +
                            " centers=" + std::to_string(c.aoiSupplementCenters) +
                            " remainingCandidateGroups=" + std::to_string(remaining));
                }
            } else {
                c.route.clear();
                c.cursor = 0;
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "AOI supplement " + std::string(remaining == 0 ? "complete" : "incomplete") +
                        " scene=" + std::to_string(c.routeScene) +
                        " centers=" + std::to_string(c.aoiSupplementCenters) +
                        " remainingCandidateGroups=" + std::to_string(remaining) +
                        " zero=" + std::to_string(c.aoiSupplementZero));
            }
        } else if (!c.aoiMainSweepDone) {
            c.aoiMainSweepDone = true;
            const std::uint64_t mainKills =
                c.kills.load(std::memory_order_relaxed) - c.aoiStaticPassKillsStart;
            const int remaining = CountRemainingCandidateGroups(c, runtime);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI static sweep pass=1 scene=" + std::to_string(c.routeScene) +
                    " points=" + std::to_string(c.route.size()) +
                    " kills=" + std::to_string(mainKills) +
                    " remainingCandidateGroups=" + std::to_string(remaining));
            if (remaining != 0) {
                Visit next;
                int aliveGroups = 0;
                int aliveUnits = 0;
                if (BuildAoiSupplementCenter(c, runtime, next, aliveGroups, aliveUnits)) {
                    c.route.assign(1, next);
                    c.cursor = 0;
                    c.aoiSupplementActive = true;
                    c.aoiSupplementCenters = 1;
                    c.aoiSupplementZero = 0;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "AOI supplement center=1 scene=" + std::to_string(c.routeScene) +
                            " x=" + std::to_string(next.x) +
                            " z=" + std::to_string(next.z) +
                            " aliveGroups=" + std::to_string(aliveGroups) +
                            " aliveUnits=" + std::to_string(aliveUnits));
                } else {
                    c.route.clear();
                    c.cursor = 0;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "AOI supplement unavailable scene=" + std::to_string(c.routeScene) +
                            " remainingCandidateGroups=" + std::to_string(remaining));
                }
            }
        }
    }
    if (kLegacyOrdinarySweep && c.stageOrdinary && s.aoiScan != 0 && s.routeMode == 0 &&
        !c.route.empty() && c.cursor >= c.route.size()) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "legacy ordinary sweep done scene=" + std::to_string(c.routeScene) +
                " points=" + std::to_string(c.route.size()) +
                " kills=" + std::to_string(c.kills.load(std::memory_order_relaxed)) +
                " variety seen=" + std::to_string(c.sweepSeen.size()) +
                " variants=" + std::to_string(c.sweepVariants.size()) +
                " lateFlips=" + std::to_string(c.lateFlipLogs));
        c.sweepSeen.clear();
        c.sweepVariants.clear();
        c.lateFlipLogs = 0;
    }
    if (StartCurrent(c, s, player, now)) return;
    RouteExhausted(c, runtime, s, player, now);
}

void BeginNextRound(Context& c, const Settings& s, Clock::time_point now) {
    for (auto& done : c.done) done = false;
    for (auto& remain : c.bossRemain) remain = false;
    c.ordinarySnapshotValid = false;
    c.restoreActive = false;
    c.stageOrdinary = false;
    c.sweepPositions.clear();
    c.roundStarted = now;
    c.waitUntil = {};
    c.route.clear();
    c.aoiCandidates.clear();
    c.aoiPlannedCoverage = 0.0;
    c.aoiMeasuredCoverage = 0.0;
    c.aoiEmptyCenters = 0;
    c.aoiMainSweepDone = false;
    c.aoiSupplementActive = false;
    c.aoiSupplementCenters = 0;
    c.aoiSupplementZero = 0;
    c.aoiSupplementSkipped.clear();
    c.cursor = 0;
    c.groupsDone = 0;
    c.passKilled = false;
    c.lastKillAt = Clock::time_point{};
    c.passStarted = now;
    c.deathCounted.clear();
    const auto selected = SelectedScenes(s);
    int target = c.loopStartScene;
    if (std::find(selected.begin(), selected.end(), target) == selected.end())
        target = selected.empty() ? 0 : selected.front();
    c.loopStartScene = target;
    if (target != 0 && target != c.currentScene) {
        BeginSwitch(c, target, now);
    } else {
        c.phase = Phase::Scan;
        c.nextScan = now;
    }
}

void FinishScene(Context& c, Runtime& runtime, const Settings& s, Clock::time_point now) {
    const int index = SceneIndex(c.routeScene);
    if (index >= 0) c.done[index] = true;
    const std::string sceneName = SceneName(c, c.routeScene);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        Format(c, "log.scene_done", "Map {0} cleared, {1} kills so far",
            {sceneName, std::to_string(c.kills.load(std::memory_order_relaxed))}));
    c.travel.active = false;
    c.interactTried = false;
    ReleaseHold(c);
    // Query real server counts while this scene is still the current map.
    // The helper counts every selected boss object, including inactive ones,
    // and never treats unknown data as exhausted.
    if (index >= 0 && s.ordinary == 0)
        c.bossRemain[index] = SceneBossCountsRemaining(c, runtime, s, c.routeScene);
    for (const int scene : SelectedScenes(s)) {
        const int other = SceneIndex(scene);
        if (other >= 0 && !c.done[other]) {
            BeginSwitch(c, scene, now);
            return;
        }
    }
    if (s.ordinary == 0) {
        bool anyRemaining = false;
        for (const int scene : SelectedScenes(s)) {
            const int other = SceneIndex(scene);
            if (other >= 0 && c.bossRemain[other]) anyRemaining = true;
        }
        if (!anyRemaining) {
            c.running.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            c.waitUntil = {};
            c.current = "全部首领击杀，挑战次数耗尽";
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, c.current);
            return;
        }
    }
    if (c.roundStarted == Clock::time_point{}) c.roundStarted = now;
    const auto cycle = std::chrono::milliseconds(
        static_cast<int>(RoundCycleSeconds(s) * 1000.0));
    // Boss challenges refresh on a 60s cycle, ordinary Kibo on the UI 610s
    // cycle.  The cycle is anchored at the first kill and skipped when the
    // first-to-last kill span already covers the whole cycle.
    auto first = c.roundStarted;
    auto last = now;
    if (c.passKilled && c.passStarted != Clock::time_point{}) {
        first = c.passStarted;
        if (c.lastKillAt != Clock::time_point{}) last = c.lastKillAt;
    }
    const auto span = last > first ? last - first : Clock::duration::zero();
    if (span >= cycle) {
        BeginNextRound(c, s, now);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "cycle span elapsed; starting next round");
        return;
    }
    const auto cycleEnd = first + cycle;
    if (now < cycleEnd) {
        c.phase = Phase::Wait;
        c.waitUntil = cycleEnd;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            c.text.Text("log.pass_done", "Both maps cleared, waiting for respawn"));
        return;
    }
    BeginNextRound(c, s, now);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "cycle elapsed; starting next round");
}

bool SceneHasTargets(const Context& c, int scene, const Settings& s) {
    for (const auto& point : c.points) {
        if (point.scene != scene) continue;
        if (point.kind != 'f' && point.kind != 'b') continue;
        const auto category = c.bossTable.Of(point.petId);
        if (category == Category::Protected || !Enabled(s, category)) continue;
        return true;
    }
    return false;
}

std::string EmptyRouteHint(Context& c, const Settings& s) {
    if (s.ordinary == 0 && s.elite == 0 && s.boss == 0 && s.weekly == 0)
        return c.text.Text("hint.no_switch", "No kill target is enabled");
    if (s.ordinary == 0 && s.elite == 0 && s.boss == 0 && s.weekly != 0)
        return c.text.Text("hint.no_weekly", "The selected maps have no weekly boss");
    return c.text.Text("hint.no_targets", "The selected maps have no enabled target");
}

// AOI sweep source: cluster every fixed/random enemy object position into
// scan points. This covers wild/random spawns the static table does not list,
// so the planned AOI centers can be kept to the server-active objects.
// 0.4.9 ordinary route: walk the map-object order, keep at most 45 points at
// least 120 m apart. This is the fixed dense route that produced the historic
// 9m19s / 1302-kill two-map run.
std::vector<Visit> BuildFixedSpacingRoute(int scene, const std::vector<AoiCandidate>& candidates,
                                          double spacing, std::size_t limit) {
    std::vector<Visit> route;
    if (spacing <= 0 || limit == 0) return route;
    const double spacing2 = spacing * spacing;
    for (const auto& candidate : candidates) {
        bool duplicate = false;
        for (const auto& visit : route) {
            const double dx = visit.x - candidate.x;
            const double dz = visit.z - candidate.z;
            if (dx * dx + dz * dz < spacing2) { duplicate = true; break; }
        }
        if (duplicate) continue;
        Visit visit;
        visit.scene = scene;
        visit.x = static_cast<float>(candidate.x);
        visit.y = static_cast<float>(candidate.y);
        visit.z = static_cast<float>(candidate.z);
        visit.groups = 1;
        visit.stage = Stage::Cluster;
        route.push_back(visit);
        if (route.size() >= limit) break;
    }
    return route;
}

std::vector<Visit> BuildAoiCenters(int scene, const std::vector<AoiCandidate>& candidates,
                                   double coverage, int minimumCenters = 0) {
    std::vector<Visit> route;
    if (coverage <= 0 || !std::isfinite(coverage) || candidates.empty()) return route;
    const double radius2 = coverage * coverage;
    std::vector<char> covered(candidates.size(), 0);
    std::vector<char> used(candidates.size(), 0);
    std::vector<Vector3> centers;
    std::size_t coveredCount = 0;
    const auto markCovered = [&](const Vector3& center) {
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            if (covered[i]) continue;
            const double dx = candidates[i].x - center.x;
            const double dy = candidates[i].y - center.y;
            const double dz = candidates[i].z - center.z;
            if (dx * dx + dy * dy + dz * dz <= radius2) {
                covered[i] = 1;
                ++coveredCount;
            }
        }
    };
    const auto firstPoint = [&](std::size_t index) {
        return Vector3{static_cast<float>(candidates[index].x),
            static_cast<float>(candidates[index].y),
            static_cast<float>(candidates[index].z)};
    };
    centers.push_back(firstPoint(0));
    used[0] = 1;
    markCovered(centers.back());
    while (centers.size() < candidates.size() &&
           (coveredCount < candidates.size() ||
            centers.size() < static_cast<std::size_t>(minimumCenters))) {
        double bestDistance = -1.0;
        std::size_t best = 0;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            if (used[i]) continue;
            double nearest = std::numeric_limits<double>::max();
            for (const auto& center : centers) {
                const double dx = candidates[i].x - center.x;
                const double dy = candidates[i].y - center.y;
                const double dz = candidates[i].z - center.z;
                nearest = std::min(nearest, dx * dx + dy * dy + dz * dz);
            }
            if (nearest > bestDistance) {
                bestDistance = nearest;
                best = i;
            }
        }
        if (bestDistance < 0.0) break;
        centers.push_back(firstPoint(best));
        used[best] = 1;
        markCovered(centers.back());
    }
    for (const auto& center : centers) {
        Visit visit;
        visit.scene = scene;
        visit.x = center.x;
        visit.y = center.y;
        visit.z = center.z;
        visit.groups = 1;
        visit.stage = Stage::Cluster;
        route.push_back(visit);
    }
    return route;
}

// 0.18.7 used at most 45 planning points at 8x (56 * 8 = 448 m). Keep that
// reference density when the measured AOI coverage is larger: area scaling
// reduces the centre count at 16x to about 13 instead of the 3-4 coverage-only
// centres that left a long low-yield supplement tail in 0.40.1.
int PlannedAoiCenterCount(double coverage) {
    if (coverage <= 0 || !std::isfinite(coverage)) return 0;
    constexpr double kReferenceCoverage = 448.0;
    constexpr int kReferenceCenters = 45;
    const double ratio = kReferenceCoverage / coverage;
    const int scaled = static_cast<int>(std::lround(kReferenceCenters * ratio * ratio));
    return std::clamp(scaled, 1, kReferenceCenters);
}

std::vector<Visit> BuildSnapshotSweepRoute(Context& c, Runtime& r, const WorldView& view,
                                           int scene, double coverage) {
    std::vector<Visit> route;
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        const Method* getIds = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
            {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"}, false);
        const Method* getServer = r.TryMethod(mapClass, "GetServerData", "@ref", {"System.Int32"});
        if (getIds == nullptr) return route;
        Object* manager = view.worldManager ? view.worldManager : view.storeManager;
        if (manager == nullptr) return route;
        const Method* getPos = r.TryMethod(r.Api().v1.il2cpp_object_get_class(manager),
            "GetWorldMapCreatePos", "System.Boolean", {"System.Int32", "UnityEngine.Vector3&"});
        if (getPos == nullptr) return route;
        std::vector<Vector3> positions;
        c.aoiCandidates.clear();
        c.aoiMeasuredCoverage = 0.0;
        int objects = 0;
        int activeObjects = 0;
        for (const char* typeName : {"FixedEnemies", "RandomEnemies"}) {
            int type{};
            try {
                type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", typeName);
            } catch (...) {
                continue;
            }
            auto sceneArg = scene;
            auto typeArg = type;
            Object* list = r.Invoke(getIds, view.map, {&sceneArg, &typeArg});
            if (list == nullptr) continue;
            for (auto* item : r.Items(list)) {
                auto id = r.Value<std::int32_t>(item);
                ++objects;
                Object* data = getServer ? r.Invoke(getServer, view.map, {&id}) : nullptr;
                bool active = true;
                bool complete = false;
                if (data != nullptr) {
                    auto* dataClass = r.Api().v1.il2cpp_object_get_class(data);
                    if (auto* field = r.TryField(dataClass, "active", "System.Boolean"))
                        active = r.Read<bool>(data, field);
                    if (auto* field = r.TryField(dataClass, "complete", "System.Boolean"))
                        complete = r.Read<bool>(data, field);
                } else {
                    active = false;
                }
                if (active && !complete) ++activeObjects;
                Vector3 point{};
                auto* boxed = r.Invoke(getPos, manager, {&id, &point});
                if (boxed == nullptr || !r.Value<bool>(boxed)) continue;
                if (!kLegacyOrdinarySweep) {
                    if (c.stageOrdinary &&
                        NearBossPoint(c, scene, point.x, point.z))
                        continue;
                    if (!SnapshotTargetAllowed(c, r, scene, id, point))
                        continue;
                }
                const AoiCandidate candidate{id, point.x, point.y, point.z};
                positions.push_back(point);
                c.aoiCandidates.push_back(candidate);
            }
        }
        if (coverage <= 0 || !std::isfinite(coverage) || c.aoiCandidates.empty()) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "route snapshot sweep scene " + std::to_string(scene) +
                    " coverage unavailable; positions=" +
                    std::to_string(positions.size()) + " objects=" +
                    std::to_string(objects) + " active=" +
                    std::to_string(activeObjects));
            return route;
        }
        c.aoiPlannedCoverage = coverage;
        int plannedCenters = 0;
        if (kLegacyOrdinarySweep) {
            plannedCenters = 45;
            route = BuildFixedSpacingRoute(scene, c.aoiCandidates, 120.0, 45);
        } else {
            plannedCenters = PlannedAoiCenterCount(coverage);
            route = BuildAoiCenters(scene, c.aoiCandidates, coverage, plannedCenters);
        }
        double maxNearest = 0.0;
        for (const auto& candidate : c.aoiCandidates) {
            double nearest = std::numeric_limits<double>::max();
            for (const auto& center : route) {
                const double dx = candidate.x - center.x;
                const double dy = candidate.y - center.y;
                const double dz = candidate.z - center.z;
                nearest = std::min(nearest, dx * dx + dy * dy + dz * dz);
            }
            if (!route.empty())
                maxNearest = std::max(maxNearest, std::sqrt(nearest));
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "route snapshot sweep scene " + std::to_string(scene) +
                " positions=" + std::to_string(positions.size()) +
                " objects=" + std::to_string(objects) +
                " active=" + std::to_string(activeObjects) +
                " coverage=" + std::to_string(coverage) +
                " targetCenters=" + std::to_string(plannedCenters) +
                " visits=" + std::to_string(route.size()));
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI static coverage scene=" + std::to_string(scene) +
                " candidates=" + std::to_string(c.aoiCandidates.size()) +
                " visits=" + std::to_string(route.size()) +
                " maxNearest=" + std::to_string(maxNearest) +
                " coverage=" + std::to_string(coverage));
        std::vector<Vector3> fixedPoints;
        for (const auto& point : c.points) {
            if (point.scene != scene || point.kind != 'f') continue;
            const Category category = c.bossTable.Of(point.petId);
            if (category == Category::Protected || category == Category::Boss ||
                category == Category::Weekly)
                continue;
            if (NearBossPoint(c, scene, point.x, point.z)) continue;
            bool duplicate = false;
            for (const auto& other : fixedPoints) {
                const double dx = other.x - point.x;
                const double dy = other.y - point.y;
                const double dz = other.z - point.z;
                if (dx * dx + dy * dy + dz * dz < 16.0) { duplicate = true; break; }
            }
            if (!duplicate)
                fixedPoints.push_back(Vector3{static_cast<float>(point.x),
                    static_cast<float>(point.y), static_cast<float>(point.z)});
        }
        int fixedMissed = 0;
        double fixedMaxNearest = 0.0;
        for (const auto& point : fixedPoints) {
            double nearest = std::numeric_limits<double>::max();
            for (const auto& center : route) {
                const double dx = point.x - center.x;
                const double dy = point.y - center.y;
                const double dz = point.z - center.z;
                nearest = std::min(nearest, dx * dx + dy * dy + dz * dz);
            }
            const double distance = route.empty() ? 0.0 : std::sqrt(nearest);
            fixedMaxNearest = std::max(fixedMaxNearest, distance);
            if (distance > coverage) ++fixedMissed;
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI fixed coverage scene=" + std::to_string(scene) +
                " fixed=" + std::to_string(fixedPoints.size()) +
                " missed=" + std::to_string(fixedMissed) +
                " maxNearest=" + std::to_string(fixedMaxNearest) +
                " coverage=" + std::to_string(coverage));
    } catch (...) {}
    return route;
}

std::vector<Visit> BuildBossRoute(Context& c, int scene, const Settings& s,
                                  const CabbirdUnityPlayerSnapshotV1& player) {
    std::vector<Visit> route;
    for (const auto& point : c.points) {
        if (point.scene != scene || point.kind != 'b') continue;
        const auto category = c.bossTable.Of(point.petId);
        if (category == Category::Protected || !Enabled(s, category)) continue;
        bool duplicate = false;
        for (const auto& visit : route) {
            const double dx = visit.x - point.x, dz = visit.z - point.z;
            if (dx * dx + dz * dz < 25.0) { duplicate = true; break; }
        }
        if (duplicate) continue;
        Visit visit;
        visit.scene = scene;
        visit.x = point.x;
        visit.y = point.y;
        visit.z = point.z;
        visit.groups = 1;
        visit.stage = Stage::Route;
        visit.boss = true;
        route.push_back(visit);
    }
    std::sort(route.begin(), route.end(), [&](const Visit& a, const Visit& b) {
        const double ax = a.x - player.position[0], az = a.z - player.position[2];
        const double bx = b.x - player.position[0], bz = b.z - player.position[2];
        return ax * ax + az * az < bx * bx + bz * bz;
    });
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "boss route scene " + std::to_string(scene) + " visits=" +
            std::to_string(route.size()));
    return route;
}

Object* ResolveEnemyRow(Runtime& r, int enemyConfig) {
    if (enemyConfig <= 0) return nullptr;
    try {
        auto* tableClass = r.Class("Azur.Gameplay.Table.TDEnemyTable");
        if (tableClass == nullptr) return nullptr;
        const Method* one = r.TryMethod(tableClass, "GetData",
            "Azur.Gameplay.Table.TDEnemy", {"System.Int32"});
        const Method* two = r.TryMethod(tableClass, "GetData",
            "Azur.Gameplay.Table.TDEnemy", {"System.Int32", "System.Int32"});
        const auto getRow = [&](int id) -> Object* {
            if (id <= 0) return nullptr;
            Object* row = nullptr;
            if (one != nullptr) {
                int idArg = id;
                row = r.Invoke(one, nullptr, {&idArg});
            }
            if (row == nullptr && two != nullptr) {
                int idArg = id;
                int extra = 0;
                row = r.Invoke(two, nullptr, {&idArg, &extra});
            }
            return row;
        };
        // WorldMapObjCfgData.expandId is normally the enemy PACK id, not the
        // TDEnemy row id. MapBossRefreshInfo owns the pack->enemy mapping.
        int enemyId = 0;
        try {
            auto* mapClass = r.Class(
                "Azur.Gameplay.World.Service.Map.MapBossRefreshInfo");
            const Method* byPack = mapClass
                ? r.TryMethod(mapClass, "GetEnemyIdByEnemyPackId",
                    "System.Int32", {"System.Int32"}, true)
                : nullptr;
            if (byPack != nullptr) {
                int packId = enemyConfig;
                auto* boxed = r.Invoke(byPack, nullptr, {&packId});
                if (boxed != nullptr) enemyId = r.Value<std::int32_t>(boxed);
            }
        } catch (...) {}
        Object* row = enemyId > 0 ? getRow(enemyId) : nullptr;
        if (row == nullptr) row = getRow(enemyConfig);
        if (row == nullptr) {
            // Some world-map expand ids are TDEnemyPack ids rather than TDEnemy
            // row ids; native_aura resolves these through TDEnemyPackTable.
            try {
                auto* packTable = r.Class("Azur.Gameplay.Table.TDEnemyPackTable");
                const Method* packOne = packTable
                    ? r.TryMethod(packTable, "GetData",
                        "Azur.Gameplay.Table.TDEnemyPack", {"System.Int32"})
                    : nullptr;
                const Method* packTwo = packTable
                    ? r.TryMethod(packTable, "GetData",
                        "Azur.Gameplay.Table.TDEnemyPack",
                        {"System.Int32", "System.Boolean"})
                    : nullptr;
                Object* pack = nullptr;
                if (packOne != nullptr) {
                    int idArg = enemyConfig;
                    pack = r.Invoke(packOne, nullptr, {&idArg});
                }
                if (pack == nullptr && packTwo != nullptr) {
                    int idArg = enemyConfig;
                    bool errors = false;
                    pack = r.Invoke(packTwo, nullptr, {&idArg, &errors});
                }
                if (pack != nullptr) {
                    auto* packClass = r.Api().v1.il2cpp_object_get_class(pack);
                    int packEnemyId = 0;
                    if (auto* field = r.TryField(packClass, "enemyId", "System.Int32"))
                        packEnemyId = r.Read<std::int32_t>(pack, field);
                    else if (auto* getter = r.TryMethod(packClass, "get_enemyId",
                                 "System.Int32")) {
                        auto* boxed = r.Invoke(getter, pack);
                        if (boxed != nullptr)
                            packEnemyId = r.Value<std::int32_t>(boxed);
                    }
                    if (packEnemyId > 0) row = getRow(packEnemyId);
                }
            } catch (...) {}
        }
        return row;
    } catch (...) {}
    return nullptr;
}

int ReadEnemyBossId(Runtime& r, int enemyConfig) {
    try {
        Object* row = ResolveEnemyRow(r, enemyConfig);
        if (row == nullptr) return 0;
        auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
        if (auto* field = r.TryField(rowClass, "bossId", "System.Int32"))
            return r.Read<std::int32_t>(row, field);
        if (auto* field = r.TryField(rowClass, "bossId", "System.UInt32")) {
            const auto value = r.Read<std::uint32_t>(row, field);
            return value > 0x7fffffffU ? 0 : static_cast<std::int32_t>(value);
        }
        if (auto* getter = r.TryMethod(rowClass, "get_bossId", "System.Int32")) {
            auto* boxed = r.Invoke(getter, row);
            if (boxed != nullptr) return r.Value<std::int32_t>(boxed);
        }
        if (auto* getter = r.TryMethod(rowClass, "get_bossId", "System.UInt32")) {
            auto* boxed = r.Invoke(getter, row);
            if (boxed != nullptr) {
                const auto value = r.Value<std::uint32_t>(boxed, "System.UInt32");
                return value > 0x7fffffffU ? 0 : static_cast<std::int32_t>(value);
            }
        }
    } catch (...) {}
    return 0;
}

int ReadEnemyPetId(Runtime& r, int enemyConfig) {
    try {
        Object* row = ResolveEnemyRow(r, enemyConfig);
        if (row == nullptr) return 0;
        auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
        if (auto* getter = r.TryMethod(rowClass, "get_petId", "System.Int32")) {
            auto* boxed = r.Invoke(getter, row);
            if (boxed != nullptr) return r.Value<std::int32_t>(boxed);
        }
        if (auto* field = r.TryField(rowClass, "petId", "System.Int32"))
            return r.Read<std::int32_t>(row, field);
    } catch (...) {}
    return 0;
}

bool ProbeEnemyCountMapping(Context& c, Runtime& r) {
    WorldView view;
    std::string detail;
    if (!OpenWorld(r, view, detail)) return false;
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        const Method* tryCount = r.TryMethod(mapClass, "TryGetBossRefreshCount",
            "System.Boolean",
            {"System.Int32", "System.UInt32", "System.UInt32&"});
        if (tryCount == nullptr) {
            tryCount = r.TryMethod(mapClass, "TryGetBossRefreshCount", "System.Boolean",
                {"System.Int32", "System.UInt32", "System.UInt32"});
        }
        int sceneArg = 101;
        for (const int config : {113, 114, 9007, 9025, 9013, 9012}) {
            int enemyId = 0;
            try {
                auto* mapServiceClass = r.Class(
                    "Azur.Gameplay.World.Service.Map.MapBossRefreshInfo");
                const Method* byPack = mapServiceClass
                    ? r.TryMethod(mapServiceClass, "GetEnemyIdByEnemyPackId",
                        "System.Int32", {"System.Int32"}, true)
                    : nullptr;
                if (byPack != nullptr) {
                    int packId = config;
                    auto* boxed = r.Invoke(byPack, nullptr, {&packId});
                    if (boxed != nullptr) enemyId = r.Value<std::int32_t>(boxed);
                }
            } catch (...) {}
            Object* row = ResolveEnemyRow(r, config);
            const int petId = ReadEnemyPetId(r, config);
            const int bossId = ReadEnemyBossId(r, config);
            bool present = false;
            std::uint32_t count = 0;
            if (tryCount != nullptr && bossId > 0) {
                auto candidate = static_cast<std::uint32_t>(bossId);
                auto* boxed = r.Invoke(tryCount, view.map,
                    {&sceneArg, &candidate, &count});
                present = boxed ? r.Value<bool>(boxed) : false;
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "count mapping probe config=" + std::to_string(config) +
                    " enemyId=" + std::to_string(enemyId) +
                    " row=" + (row ? "1" : "0") +
                    " pet=" + std::to_string(petId) +
                    " boss=" + std::to_string(bossId) +
                    " present=" + (present ? "1:" : "0:") +
                    std::to_string(present ? count : 0));
        }
        return true;
    } catch (...) {
        return false;
    }
}

// Real server count check for stopping: enumerate all fixed-enemy objects of the
// current scene (including inactive ones), resolve their enemy pet/category and
// challenge bossId, and query MapBossRefreshInfo. Small-boss challenge counts
// only come from catalog b points; daily/weekly bosses may also be extra
// spawners ("boss" category), so those are classified by petId rather than by a
// b-point match. Unknown data keeps looping rather than stopping early.
bool SceneBossCountsRemaining(Context& c, Runtime& r, const Settings& s, int scene) {
    if (s.elite == 0 && s.boss == 0 && s.weekly == 0) return false;
    WorldView view;
    std::string detail;
    if (!OpenWorld(r, view, detail)) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss counts scene=" + std::to_string(scene) + " map unavailable; keep looping");
        return true;
    }
    if (CurrentScene(r, view) != scene) return true;
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        const Method* getIds = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
            {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
        if (getIds == nullptr) return true;
        int type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", "FixedEnemies");
        int sceneArg = scene;
        auto* list = r.Invoke(getIds, view.map, {&sceneArg, &type});
        if (list == nullptr) return true;
        std::vector<int> ids;
        for (auto* item : r.Items(list)) ids.push_back(r.Value<std::int32_t>(item));
        if (ids.empty()) {
            if (const Method* getIdsAll = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
                    {"Lens.Gameplay.Modules.Azur.EWorldObjectType"})) {
                auto* all = r.Invoke(getIdsAll, view.map, {&type});
                if (all != nullptr)
                    for (auto* item : r.Items(all)) ids.push_back(r.Value<std::int32_t>(item));
            }
        }
        auto* worldTableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
        const Method* getWorldRow = worldTableClass
            ? r.TryMethod(worldTableClass, "GetData", "Azur.Gameplay.Table.TDWorldmap",
                {"System.Int32", "System.Int32"}, true)
            : nullptr;
        if (getWorldRow == nullptr) return true;
        const Method* getDynamic = r.TryMethod(mapClass, "GetDynamicData", "@ref",
            {"System.Int32"});
        const Method* tryCount = r.TryMethod(mapClass, "TryGetBossRefreshCount",
            "System.Boolean",
            {"System.Int32", "System.UInt32", "System.UInt32&"});
        if (tryCount == nullptr) {
            tryCount = r.TryMethod(mapClass, "TryGetBossRefreshCount", "System.Boolean",
                {"System.Int32", "System.UInt32", "System.UInt32"});
        }
        if (tryCount == nullptr) return true;
        int checked = 0, zero = 0, unknown = 0, remaining = 0;
        for (const int id : ids) {
            if (id <= 0) continue;
            int idArg = id;
            auto* row = r.Invoke(getWorldRow, nullptr, {&idArg, &sceneArg});
            if (row == nullptr) continue;
            auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
            Vector3 point{};
            if (const Method* getPos = r.TryMethod(rowClass, "get_Position",
                    "UnityEngine.Vector3")) {
                auto* boxed = r.Invoke(getPos, row);
                if (boxed != nullptr) point = r.Value<Vector3>(boxed, "UnityEngine.Vector3");
            }
            int enemyConfig = 0;
            if (const Method* getExpand = r.TryMethod(rowClass, "get_expandId",
                    "System.Int32")) {
                auto* boxed = r.Invoke(getExpand, row);
                if (boxed != nullptr) enemyConfig = r.Value<std::int32_t>(boxed);
            }
            if ((point.x == 0 && point.y == 0 && point.z == 0) || enemyConfig <= 0)
                continue;
            const int petId = ReadEnemyPetId(r, enemyConfig);
            Category category = petId > 0 ? c.bossTable.Of(petId) : Category::Ordinary;
            double best = 1e9;
            Category pointCategory = Category::Ordinary;
            for (const auto& p : c.points) {
                if (p.scene != scene || p.kind != 'b') continue;
                const double dx = p.x - point.x, dz = p.z - point.z;
                const double d = dx * dx + dz * dz;
                if (d < best) {
                    best = d;
                    pointCategory = c.bossTable.Of(p.petId);
                }
            }
            const bool nearBossPoint = best <= 81.0;
            if (category == Category::Protected) continue;
            // Small-boss challenge counts belong to world-map b points. The
            // same-name wild Elite mobs are ordinary targets, not challenge
            // counts, so require the b-point match for Elite.
            if (category == Category::Elite && !nearBossPoint) continue;
            if (category == Category::Elite && nearBossPoint) category = pointCategory;
            if (category != Category::Elite && category != Category::Boss &&
                category != Category::Weekly)
                continue;
            if (!Enabled(s, category)) continue;
            ++checked;
            if (enemyConfig <= 0) {
                ++unknown;
                remaining = 1;
                continue;
            }
            const int enemyBossId = ReadEnemyBossId(r, enemyConfig);
            if (enemyBossId <= 0) {
                ++unknown;
                remaining = 1;
                continue;
            }
            std::uint32_t countValue = 0;
            auto candidate = static_cast<std::uint32_t>(enemyBossId);
            auto* boxed = r.Invoke(tryCount, view.map,
                {&sceneArg, &candidate, &countValue});
            const bool present = boxed ? r.Value<bool>(boxed) : false;
            if (!present) {
                ++unknown;
                remaining = 1;
                continue;
            }
            if (countValue == 0) {
                ++zero;
            } else {
                remaining = 1;
            }
        }
        // Daily-boss extras can also be AffixBoss objects from the reborn list;
        // they are not part of FixedEnemies above. Count them too when the daily
        // boss switch is on.
        if (s.boss != 0) {
            const Method* fromReborn = r.TryMethod(mapClass,
                "GetObjectsIdByTypeFromRebornPos", "@ref",
                {"Lens.Gameplay.Modules.Azur.EWorldObjectType"});
            if (fromReborn != nullptr) {
                int affixType = r.Enum(
                    "Lens.Gameplay.Modules.Azur.EWorldObjectType", "AffixBoss");
                auto* affixList = r.Invoke(fromReborn, view.map, {&affixType});
                for (auto* item : affixList ? r.Items(affixList) : std::vector<Object*>{}) {
                    const int id = r.Value<std::int32_t>(item);
                    if (id <= 0) continue;
                    int idArg = id;
                    Object* dynamic = getDynamic
                        ? r.Invoke(getDynamic, view.map, {&idArg}) : nullptr;
                    if (dynamic == nullptr) continue;
                    auto* dynClass = r.Api().v1.il2cpp_object_get_class(dynamic);
                    int mapId = 0;
                    if (auto* field = r.TryField(dynClass, "mapId", "System.Int32"))
                        mapId = r.Read<std::int32_t>(dynamic, field);
                    if (mapId != 0 && mapId != scene) continue;
                    int enemyConfig = 0;
                    if (auto* field = r.TryField(dynClass, "expandId", "System.Int32"))
                        enemyConfig = r.Read<std::int32_t>(dynamic, field);
                    if (enemyConfig <= 0) {
                        auto* row = r.Invoke(getWorldRow, nullptr, {&idArg, &sceneArg});
                        if (row != nullptr) {
                            auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
                            if (const Method* getExpand = r.TryMethod(rowClass,
                                    "get_expandId", "System.Int32")) {
                                auto* boxed = r.Invoke(getExpand, row);
                                if (boxed != nullptr)
                                    enemyConfig = r.Value<std::int32_t>(boxed);
                            }
                        }
                    }
                    Category category = s.boss != 0 ? Category::Boss : Category::Ordinary;
                    if (enemyConfig > 0) {
                        const int petId = ReadEnemyPetId(r, enemyConfig);
                        if (petId > 0) category = c.bossTable.Of(petId);
                    }
                    if (category != Category::Boss && category != Category::Weekly)
                        category = Category::Boss; // affix extras are daily bosses
                    if (category == Category::Protected || !Enabled(s, category))
                        continue;
                    ++checked;
                    if (enemyConfig <= 0) {
                        ++unknown;
                        remaining = 1;
                        continue;
                    }
                    const int enemyBossId = ReadEnemyBossId(r, enemyConfig);
                    if (enemyBossId <= 0) {
                        ++unknown;
                        remaining = 1;
                        continue;
                    }
                    std::uint32_t countValue = 0;
                    auto candidate = static_cast<std::uint32_t>(enemyBossId);
                    auto* boxed = r.Invoke(tryCount, view.map,
                        {&sceneArg, &candidate, &countValue});
                    const bool present = boxed ? r.Value<bool>(boxed) : false;
                    if (!present) {
                        ++unknown;
                        remaining = 1;
                    } else if (countValue > 0) {
                        remaining = 1;
                    } else {
                        ++zero;
                    }
                }
            }
        }
        if (checked == 0) {
            // No FixedEnemies object was enumerated for a selected boss
            // category, but the scene has catalog b points for that category.
            // That usually means the boss is temporarily unloaded; counts may
            // still be non-zero, so do not stop on the empty snapshot.
            bool staticSelected = false;
            for (const auto& p : c.points) {
                if (p.scene != scene || p.kind != 'b') continue;
                const Category category = c.bossTable.Of(p.petId);
                if ((category == Category::Elite || category == Category::Boss ||
                     category == Category::Weekly) &&
                    Enabled(s, category)) {
                    staticSelected = true;
                    break;
                }
            }
            if (staticSelected) {
                ++unknown;
                remaining = 1;
            }
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss counts scene=" + std::to_string(scene) + " checked=" +
                std::to_string(checked) + " zero=" + std::to_string(zero) +
                " unknown=" + std::to_string(unknown) +
                " remaining=" + (remaining ? "1" : "0"));
        return remaining != 0;
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss counts scene=" + std::to_string(scene) + " exception; keep looping");
        return true;
    }
}

void LogBossRefreshDictionary(Context& c, Runtime& r, const WorldView& view, int scene) {
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        auto* refreshField = r.TryField(mapClass, "m_bossRefreshInfo",
            "Azur.Gameplay.World.Service.Map.MapBossRefreshInfo");
        if (refreshField == nullptr)
            refreshField = r.TryField(mapClass, "m_bossRefreshInfo", "@ref");
        if (refreshField == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss refresh dict: field unavailable");
            return;
        }
        Object* refresh = r.Read<Object*>(view.map, refreshField);
        if (refresh == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss refresh dict: null");
            return;
        }
        auto* refreshClass = r.Api().v1.il2cpp_object_get_class(refresh);
        auto* dictField = r.TryField(refreshClass, "m_refreshInfos", "@ref");
        if (dictField == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss refresh dict: map field unavailable");
            return;
        }
        Object* dict = r.Read<Object*>(refresh, dictField);
        if (dict == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss refresh dict: null map");
            return;
        }
        const auto keys = r.Keys(dict);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss refresh dict scene=" + std::to_string(scene) + " keys=" +
                std::to_string(keys.size()));
        for (std::size_t i = 0; i < keys.size() && i < 16; ++i) {
            const std::int64_t key = r.Value<std::int64_t>(keys[i]);
            const std::uint64_t raw = static_cast<std::uint64_t>(key);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss refresh key=" + std::to_string(key) + " high=" +
                    std::to_string(static_cast<std::uint32_t>(raw >> 32)) + " low=" +
                    std::to_string(static_cast<std::uint32_t>(raw & 0xffffffffULL)));
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("boss refresh dict exception: ") + error.what());
    } catch (...) {}
}

std::vector<Visit> BuildLiveBossRoute(Context& c, Runtime& r, int scene, const Settings& s,
                                      const CabbirdUnityPlayerSnapshotV1& player) {
    c.liveBossDataOk = false;
    std::vector<Visit> route;
    std::vector<Visit> fallback;
    struct FixedRow {
        int id{};
        int spawner{};
        Vector3 pos{};
    };
    std::vector<FixedRow> fixedRows;
    int skippedNoCount{};
    WorldView view;
    std::string detail;
    if (!OpenWorld(r, view, detail)) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "live boss map unavailable: " + detail);
        return route;
    }
    LogBossRefreshDictionary(c, r, view, scene);
    try {
        auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
        const Method* getIds = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
            {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
        if (getIds == nullptr) return route;
        const Method* getDynamic = r.TryMethod(mapClass, "GetDynamicData", "@ref", {"System.Int32"});
        const Method* complete = r.TryMethod(mapClass, "IsObjectComplete", "System.Boolean", {"System.Int32"});
        const Method* active = r.TryMethod(mapClass, "IsDynamicObjectActive", "System.Boolean",
            {"System.Int32", "System.Int32"});
        if (complete == nullptr || active == nullptr) return route;
        auto* worldTableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
        const Method* getWorldRow = worldTableClass ? r.TryMethod(worldTableClass, "GetData",
            "Azur.Gameplay.Table.TDWorldmap", {"System.Int32", "System.Int32"}, true) : nullptr;
        int type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", "FixedEnemies");
        int sceneArg = scene;
        auto* list = r.Invoke(getIds, view.map, {&sceneArg, &type});
        if (list == nullptr) return route;
        std::vector<int> ids;
        for (auto* item : r.Items(list)) ids.push_back(r.Value<std::int32_t>(item));
        if (ids.empty()) {
            if (const Method* getIdsAll = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
                    {"Lens.Gameplay.Modules.Azur.EWorldObjectType"})) {
                auto* all = r.Invoke(getIdsAll, view.map, {&type});
                if (all != nullptr)
                    for (auto* item : r.Items(all)) ids.push_back(r.Value<std::int32_t>(item));
            }
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "live boss ids=" + std::to_string(ids.size()));
        if (s.boss != 0 && getWorldRow != nullptr) {
            for (const int id : ids) {
                if (id <= 0) continue;
                int idArg = id;
                auto* row = r.Invoke(getWorldRow, nullptr, {&idArg, &sceneArg});
                if (row == nullptr) continue;
                auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
                int rowId = 0;
                int rowCity = 0;
                int spawner = 0;
                bool idOk = true;
                bool cityOk = true;
                if (const Method* getId = r.TryMethod(rowClass, "get_id", "System.Int32")) {
                    auto* boxed = r.Invoke(getId, row);
                    if (boxed != nullptr) rowId = r.Value<std::int32_t>(boxed);
                    else idOk = false;
                }
                if (const Method* getCity = r.TryMethod(rowClass, "get_cityId", "System.Int32")) {
                    auto* boxed = r.Invoke(getCity, row);
                    if (boxed != nullptr) rowCity = r.Value<std::int32_t>(boxed);
                    else cityOk = false;
                }
                if (!idOk || !cityOk || (rowId != 0 && rowId != id) ||
                    (rowCity != 0 && rowCity != scene))
                    continue;
                Vector3 pos{};
                if (const Method* getPos = r.TryMethod(rowClass, "get_Position",
                        "UnityEngine.Vector3")) {
                    auto* boxed = r.Invoke(getPos, row);
                    if (boxed != nullptr) pos = r.Value<Vector3>(boxed, "UnityEngine.Vector3");
                }
                if (const Method* getSpawner = r.TryMethod(rowClass, "get_spawnerId",
                        "System.Int32")) {
                    auto* boxed = r.Invoke(getSpawner, row);
                    if (boxed != nullptr) spawner = r.Value<std::int32_t>(boxed);
                }
                if (spawner > 0) fixedRows.push_back(FixedRow{id, spawner, pos});
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "fixed boss rows=" + std::to_string(fixedRows.size()));
        }
        int sample{};
        for (const int id : ids) {
            if (id <= 0) continue;
            int idArg = id;
            auto* done = r.Invoke(complete, view.map, {&idArg});
            const bool isDone = done && r.Value<bool>(done);
            auto* enabled = r.Invoke(active, view.map, {&sceneArg, &idArg});
            const bool isActive = enabled && r.Value<bool>(enabled);
            Object* cfg = getDynamic ? r.Invoke(getDynamic, view.map, {&idArg}) : nullptr;
            auto* cfgClass = cfg ? r.Api().v1.il2cpp_object_get_class(cfg) : nullptr;
            int spawnerId = 0;
            int dynamicRefreshPosId = 0;
            if (cfg != nullptr) {
                try {
                    spawnerId = r.Read<std::int32_t>(cfg, "spawnerId", "System.Int32");
                } catch (...) {}
                try {
                    dynamicRefreshPosId = r.Read<std::int32_t>(cfg,
                        "dynamicRefreshPosId", "System.Int32");
                } catch (...) {}
            }
            Vector3 point{};
            int enemyConfig = 0;
            if (cfgClass != nullptr)
                if (auto* field = r.TryField(cfgClass, "pos", "UnityEngine.Vector3"))
                    point = r.Read<Vector3>(cfg, field);
            if (point.x == 0 && point.y == 0 && point.z == 0) {
                try {
                    auto* tableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
                    const Method* getRow = tableClass ? r.TryMethod(tableClass, "GetData",
                        "Azur.Gameplay.Table.TDWorldmap",
                        {"System.Int32", "System.Int32"}, true) : nullptr;
                    if (getRow != nullptr) {
                        auto* row = r.Invoke(getRow, nullptr, {&idArg, &sceneArg});
                        if (row != nullptr) {
                            const Method* getPos = r.TryMethod(
                                r.Api().v1.il2cpp_object_get_class(row), "get_Position",
                                "UnityEngine.Vector3");
                            auto* boxed = getPos ? r.Invoke(getPos, row) : nullptr;
                            if (boxed != nullptr) point = r.Value<Vector3>(boxed, "UnityEngine.Vector3");
                            if (const Method* getExpand = r.TryMethod(
                                    r.Api().v1.il2cpp_object_get_class(row), "get_expandId",
                                    "System.Int32")) {
                                auto* expand = r.Invoke(getExpand, row);
                                if (expand != nullptr)
                                    enemyConfig = r.Value<std::int32_t>(expand);
                            }
                        }
                    }
                } catch (...) {}
            }
            if (sample < 5) {
                ++sample;
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "live boss sample id=" + std::to_string(id) + " done=" +
                        (isDone ? "1" : "0") + " active=" + (isActive ? "1" : "0") +
                        " cfg=" + (cfg ? "1" : "0") + " pos=" + std::to_string(point.x) +
                        "," + std::to_string(point.z));
                if (cfg != nullptr) {
                    try {
                        const int spawner = r.Read<std::int32_t>(cfg, "spawnerId",
                            "System.Int32");
                        const int refreshPos = r.Read<std::int32_t>(cfg,
                            "dynamicRefreshPosId", "System.Int32");
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "boss cfg id=" + std::to_string(id) + " spawner=" +
                                std::to_string(spawner) + " dynamicRefreshPos=" +
                                std::to_string(refreshPos));
                        auto* tableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
                        const Method* getAll = tableClass ? r.TryMethod(tableClass,
                            "GetAllDataBySpawnerId",
                            "System.Collections.Generic.List<Azur.Gameplay.Table.TDWorldmap>",
                            {"System.Int32", "System.Int32"}, true) : nullptr;
                        if (getAll != nullptr && spawner > 0) {
                            int spawnerArg = spawner;
                            auto* rows = r.Invoke(getAll, nullptr, {&spawnerArg, &sceneArg});
                            int seen = 0;
                            for (auto* row : rows ? r.Items(rows) : std::vector<Object*>{}) {
                                if (++seen > 8) break;
                                const Method* getPos = r.TryMethod(
                                    r.Api().v1.il2cpp_object_get_class(row), "get_Position",
                                    "UnityEngine.Vector3");
                                auto* boxed = getPos ? r.Invoke(getPos, row) : nullptr;
                                const auto pos = boxed ? r.Value<Vector3>(boxed,
                                    "UnityEngine.Vector3") : Vector3{};
                                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                    "spawner row pos=" + std::to_string(pos.x) + "," +
                                        std::to_string(pos.y) + "," + std::to_string(pos.z));
                            }
                        }
                    } catch (...) {}
                }
            }
            if (isDone || !isActive) continue;
            if (point.x == 0 && point.y == 0 && point.z == 0) continue;
            Category category = Category::Ordinary;
            int bossId = 0;
            double best = 1e9;
            for (const auto& p : c.points) {
                if (p.scene != scene || p.kind != 'b') continue;
                const double dx = p.x - point.x, dz = p.z - point.z;
                const double d = dx * dx + dz * dz;
                if (d < best) {
                    best = d;
                    category = c.bossTable.Of(p.petId);
                    bossId = p.petId;
                }
            }
            if (best > 81.0 || category == Category::Protected || !Enabled(s, category)) continue;
            const Method* tryCount = nullptr;
            try {
                tryCount = r.TryMethod(mapClass, "TryGetBossRefreshCount",
                    "System.Boolean",
                    {"System.Int32", "System.UInt32", "System.UInt32&"});
            } catch (...) {}
            if (tryCount == nullptr) {
                try {
                    tryCount = r.TryMethod(mapClass, "TryGetBossRefreshCount",
                        "System.Boolean",
                        {"System.Int32", "System.UInt32", "System.UInt32"});
                } catch (...) {}
            }
            struct RefreshProbe {
                bool present{};
                std::uint32_t count{};
            };
            bool anyRefresh = false;
            bool allRefreshZero = false;
            try {
                const auto probe = [&](std::uint32_t candidate) -> RefreshProbe {
                    RefreshProbe result{};
                    if (tryCount == nullptr || candidate == 0) return result;
                    std::uint32_t value = 0;
                    auto* boxed = r.Invoke(tryCount, view.map,
                        {&sceneArg, &candidate, &value});
                    result.present = boxed ? r.Value<bool>(boxed) : false;
                    result.count = result.present ? value : 0;
                    return result;
                };
                const auto byObject = probe(static_cast<std::uint32_t>(id));
                const auto byPet = probe(static_cast<std::uint32_t>(bossId));
                const auto byConfig = probe(static_cast<std::uint32_t>(enemyConfig));
                const auto bySpawner = probe(static_cast<std::uint32_t>(spawnerId));
                const auto byDynamic = probe(static_cast<std::uint32_t>(dynamicRefreshPosId));
                const int enemyBossId = ReadEnemyBossId(r, enemyConfig);
                const auto byEnemy = probe(static_cast<std::uint32_t>(enemyBossId));
                anyRefresh = byObject.present || byPet.present || byConfig.present ||
                    bySpawner.present || byDynamic.present || byEnemy.present;
                // Only the game's own enemyPack->enemy->bossId path is
                // authoritative. If it is missing, keep the target rather than
                // skipping it on a guessed id.
                allRefreshZero = byEnemy.present && byEnemy.count == 0;
                static int countSample{};
                if (countSample < 8) {
                    ++countSample;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "boss count sample object=" + std::to_string(id) +
                            " spawner=" + std::to_string(spawnerId) +
                            " dyn=" + std::to_string(dynamicRefreshPosId) +
                            " pet=" + std::to_string(bossId) +
                            " config=" + std::to_string(enemyConfig) +
                            " enemyBossId=" + std::to_string(enemyBossId) +
                            " tryObject=" + (byObject.present ? "1:" : "0:") +
                            std::to_string(byObject.count) +
                            " tryPet=" + (byPet.present ? "1:" : "0:") +
                            std::to_string(byPet.count) +
                            " tryConfig=" + (byConfig.present ? "1:" : "0:") +
                            std::to_string(byConfig.count) +
                            " trySpawner=" + (bySpawner.present ? "1:" : "0:") +
                            std::to_string(bySpawner.count) +
                            " tryDyn=" + (byDynamic.present ? "1:" : "0:") +
                            std::to_string(byDynamic.count) +
                            " tryEnemy=" + (byEnemy.present ? "1:" : "0:") +
                            std::to_string(byEnemy.count));
                }
            } catch (...) {
                anyRefresh = false;
                allRefreshZero = false;
            }
            if (allRefreshZero) {
                ++skippedNoCount;
                continue;
            }
            Visit visit;
            visit.scene = scene;
            if (const BossCenterSeed* seed = FindBossCenterSeed(scene, bossId)) {
                visit.x = seed->x;
                visit.y = seed->y;
                visit.z = seed->z;
            } else {
                visit.x = point.x;
                visit.y = point.y;
                visit.z = point.z;
            }
            // BossKibo uses the live object position as the stop; category is
            // still resolved from the nearest static b point.
            visit.groups = 1;
            visit.stage = Stage::Route;
            visit.boss = true;
            visit.petId = bossId;
            if (isDone || !isActive) {
                fallback.push_back(visit);
            } else {
                route.push_back(visit);
            }
        }
        if (s.boss != 0) {
            // Ported from BossKibo boss_live.hpp: the daily/extras are
            // FixedEnemies objects that share a boss spawner with a catalog
            // b point, plus spawners whose spawnerReborn rule starts with 5
            // (back once a day), plus AffixBoss objects from the reborn list.
            const auto listed = [&](const Vector3& point) {
                for (const auto& p : c.points) {
                    if (p.scene != scene || p.kind != 'b') continue;
                    const double dx = p.x - point.x;
                    const double dy = p.y - point.y;
                    const double dz = p.z - point.z;
                    if (dx * dx + dy * dy + dz * dz <= 9.0) return true;
                }
                return false;
            };
            const auto present = [&](int id) {
                if (id <= 0) return false;
                int idArg = id;
                auto* done = r.Invoke(complete, view.map, {&idArg});
                if (done != nullptr && r.Value<bool>(done)) return false;
                auto* enabled = r.Invoke(active, view.map, {&sceneArg, &idArg});
                return enabled != nullptr && r.Value<bool>(enabled);
            };
            const auto addExtra = [&](const Vector3& point, const char* kind, int spawner) {
                if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
                    !std::isfinite(point.z))
                    return false;
                if (point.x == 0 && point.y == 0 && point.z == 0) return false;
                const double merge2 = 16.0;
                for (const auto& v : route) {
                    const double dx = v.x - point.x, dy = v.y - point.y, dz = v.z - point.z;
                    if (dx * dx + dy * dy + dz * dz <= merge2) return false;
                }
                for (const auto& v : fallback) {
                    const double dx = v.x - point.x, dy = v.y - point.y, dz = v.z - point.z;
                    if (dx * dx + dy * dy + dz * dz <= merge2) return false;
                }
                Vector3 stop = point;
                bool seeded = false;
                if (const ExtraBossSeed* seed = FindExtraBossSeed(scene, spawner)) {
                    stop.x = static_cast<float>(seed->x);
                    stop.y = static_cast<float>(seed->y);
                    stop.z = static_cast<float>(seed->z);
                    seeded = true;
                }
                Visit visit;
                visit.scene = scene;
                visit.x = stop.x;
                visit.y = stop.y;
                visit.z = stop.z;
                visit.groups = 1;
                visit.stage = Stage::Route;
                visit.boss = true;
                visit.petId = 0;
                visit.anyBoss = true;
                route.push_back(visit);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    std::string("boss extra stop kind=") + kind +
                        " pos=" + std::to_string(point.x) + "," + std::to_string(point.y) +
                        "," + std::to_string(point.z) + " stop=" + std::to_string(stop.x) +
                        "," + std::to_string(stop.y) + "," + std::to_string(stop.z) +
                        " spawner=" + std::to_string(spawner) +
                        " seed=" + (seeded ? "1" : "0"));
                return true;
            };
            std::set<int> bossSpawners;
            for (const auto& f : fixedRows)
                if (f.spawner > 0 && listed(f.pos)) bossSpawners.insert(f.spawner);
            int extraCount = 0;
            for (const auto& f : fixedRows) {
                if (f.spawner <= 0 || bossSpawners.count(f.spawner) == 0) continue;
                if (listed(f.pos)) continue;
                if (!present(f.id)) continue;
                if (addExtra(f.pos, "boss-spawner", f.spawner)) ++extraCount;
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss extra stops=" + std::to_string(extraCount) +
                    " bossSpawners=" + std::to_string(bossSpawners.size()));
            std::map<int, bool> dailyCache;
            const auto dailySpawner = [&](int spawner) -> bool {
                if (spawner <= 0) return false;
                const auto cached = dailyCache.find(spawner);
                if (cached != dailyCache.end()) return cached->second;
                bool daily = false;
                try {
                    auto* spawnerTable = r.Class("Azur.Gameplay.Table.TDWorldSpawnerTable");
                    const Method* getData = spawnerTable ? r.TryMethod(spawnerTable, "GetData",
                        "Azur.Gameplay.Table.TDWorldSpawner", {"System.Int32"}, true) : nullptr;
                    if (getData != nullptr) {
                        int arg = spawner;
                        auto* row = r.Invoke(getData, nullptr, {&arg});
                        if (row != nullptr) {
                            auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
                            int rowId = 0;
                            if (const Method* getId = r.TryMethod(rowClass, "get_id",
                                    "System.Int32")) {
                                auto* boxed = r.Invoke(getId, row);
                                if (boxed != nullptr) rowId = r.Value<std::int32_t>(boxed);
                            }
                            if (rowId == spawner) {
                                if (const Method* getReborn = r.TryMethod(rowClass,
                                        "get_spawnerReborn", "@ref")) {
                                    auto* reborn = r.Invoke(getReborn, row);
                                    if (reborn != nullptr) {
                                        const auto rule = r.Ints(reborn);
                                        daily = !rule.empty() && rule.front() == 5;
                                    }
                                }
                            }
                        }
                    }
                } catch (...) {}
                dailyCache[spawner] = daily;
                return daily;
            };
            int dailyCount = 0;
            for (const auto& f : fixedRows) {
                if (f.spawner <= 0 || listed(f.pos)) continue;
                if (!dailySpawner(f.spawner)) continue;
                if (!present(f.id)) continue;
                if (addExtra(f.pos, "daily-spawner", f.spawner)) ++dailyCount;
            }
            if (dailyCount > 0)
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss daily stops=" + std::to_string(dailyCount));
            const Method* fromReborn = r.TryMethod(mapClass, "GetObjectsIdByTypeFromRebornPos",
                "@ref", {"Lens.Gameplay.Modules.Azur.EWorldObjectType"});
            if (fromReborn != nullptr) {
                int affixType = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", "AffixBoss");
                auto* affixList = r.Invoke(fromReborn, view.map, {&affixType});
                std::vector<int> affixIds;
                if (affixList != nullptr)
                    for (auto* item : r.Items(affixList))
                        affixIds.push_back(r.Value<std::int32_t>(item));
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "affix boss ids=" + std::to_string(affixIds.size()));
                int affixCount = 0;
                for (const int id : affixIds) {
                    if (id <= 0 || !present(id)) continue;
                    int idArg = id;
                    Object* dynamic = getDynamic ? r.Invoke(getDynamic, view.map, {&idArg}) : nullptr;
                    if (dynamic == nullptr) continue;
                    auto* dynClass = r.Api().v1.il2cpp_object_get_class(dynamic);
                    int mapId = 0;
                    if (auto* field = r.TryField(dynClass, "mapId", "System.Int32"))
                        mapId = r.Read<std::int32_t>(dynamic, field);
                    if (mapId != 0 && mapId != scene) continue;
                    Vector3 point{};
                    if (auto* field = r.TryField(dynClass, "pos", "UnityEngine.Vector3"))
                        point = r.Read<Vector3>(dynamic, field);
                    if (addExtra(point, "affix", 0)) ++affixCount;
                }
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "affix boss stops=" + std::to_string(affixCount));
            }
        }
        c.liveBossDataOk = true;
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("live boss exception: ") + error.what());
    } catch (...) {}
    if (route.empty() && !fallback.empty()) {
        route = std::move(fallback);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "live boss fallback (presence unknown)=" + std::to_string(route.size()));
    }
    std::sort(route.begin(), route.end(), [&](const Visit& a, const Visit& b) {
        const double ax = a.x - player.position[0], az = a.z - player.position[2];
        const double bx = b.x - player.position[0], bz = b.z - player.position[2];
        return ax * ax + az * az < bx * bx + bz * bz;
    });
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "live boss route scene " + std::to_string(scene) + " visits=" +
            std::to_string(route.size()));
    c.liveBossSkipped = skippedNoCount;
    if (skippedNoCount > 0)
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "live boss skipped no-count=" + std::to_string(skippedNoCount));
    return route;
}

void TryBossInteractAt(Context& c, Runtime& r, double x, double z) {
    try {
        const Method* getMgr = r.TryMethod(kWorldClass, "get_InteractMgr", "@ref", {}, true);
        Object* mgr = getMgr ? r.Invoke(getMgr) : nullptr;
        if (mgr == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss interact: manager null");
            return;
        }
        const auto& v = r.Api().v1;
        auto* mgrClass = v.il2cpp_object_get_class(mgr);
        auto* field = v.il2cpp_class_get_field_from_name(mgrClass, "m_PendingReleaseInteracts");
        if (field == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss interact: list field missing");
            return;
        }
        auto* listClass = r.Api().il2cpp_class_from_type(v.il2cpp_field_get_type(field));
        Object* list = r.New(listClass);
        const Method* all = r.TryMethod(mgrClass, "GetAllWorldInteracts", "System.Void",
            {"System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&"});
        if (all == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss interact: GetAllWorldInteracts missing");
            return;
        }
        r.Invoke(all, mgr, {&list});
        const auto interactItems = r.Items(list);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss interact count=" + std::to_string(interactItems.size()));
        Object* best = nullptr;
        double bestDistance = 1e9;
        for (auto* item : interactItems) {
            const Method* getData = r.TryMethod(v.il2cpp_object_get_class(item), "GetData", "@ref", {});
            Object* data = getData ? r.Invoke(getData, item) : nullptr;
            if (data == nullptr) continue;
            const auto point = r.Read<Vector3>(data, "hostPosition", "UnityEngine.Vector3");
            const double dx = point.x - x, dz = point.z - z;
            const double distance = std::sqrt(dx * dx + dz * dz);
            if (distance < bestDistance) { bestDistance = distance; best = item; }
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss interact nearest=" + std::to_string(bestDistance) +
                (best == nullptr ? " (none)" : ""));
        if (best == nullptr || bestDistance > 20.0) return;
        auto* objectClass = v.il2cpp_object_get_class(best);
        const Method* getAction = r.TryMethod(objectClass, "GetAction", "@ref", {});
        Object* action = getAction ? r.Invoke(getAction, best) : nullptr;
        std::string actionName = "none";
        if (action != nullptr) {
            if (const char* name = r.Api().il2cpp_class_get_name(v.il2cpp_object_get_class(action)))
                actionName = name;
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss interact nearest=" + std::to_string(bestDistance) + " action=" + actionName);
        if (actionName.find("HitCollection") == std::string::npos &&
            actionName.find("Boss") == std::string::npos)
            return;
        const Method* trigger = r.TryMethod(objectClass, "TriggerInteract", "System.Void",
            {"Azur.Gameplay.World.WorldInteract.PlayerInteractStatus"});
        if (trigger == nullptr) return;
        int status = r.Enum("Azur.Gameplay.World.WorldInteract.PlayerInteractStatus", "Default");
        r.Invoke(trigger, best, {&status});
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss interact triggered");
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("boss interact exception: ") + error.what());
    } catch (...) {}
}

bool BossRouteCategory(const Context& c) {
    if (c.route.empty() || c.cursor >= c.route.size()) return false;
    const Visit& visit = c.route[c.cursor];
    if (visit.anyBoss) return true;
    const int pet = visit.petId;
    if (pet <= 0) return false;
    const Category category = c.bossTable.Of(pet);
    return category == Category::Boss || category == Category::Weekly;
}

struct StorySnapshot {
    bool valid{};
    bool playing{};
    int storyId{};
};

StorySnapshot ReadStorySnapshot(Runtime& r) {
    StorySnapshot snapshot;
    try {
        const Method* getMgr = r.TryMethod(kWorldClass, "get_StoryMgr", "@ref", {}, true);
        if (getMgr == nullptr) return snapshot;
        Object* mgr = r.Invoke(getMgr);
        if (mgr == nullptr) return snapshot;
        auto* cls = r.Api().v1.il2cpp_object_get_class(mgr);
        const Method* playing = r.TryMethod(cls, "get_IsPlaying", "System.Boolean");
        const Method* storyId = r.TryMethod(cls, "get_storyId", "System.Int32");
        snapshot.valid = true;
        if (playing != nullptr) {
            auto* boxed = r.Invoke(playing, mgr);
            snapshot.playing = boxed != nullptr && r.Value<bool>(boxed);
        }
        if (storyId != nullptr) {
            auto* boxed = r.Invoke(storyId, mgr);
            snapshot.storyId = boxed ? r.Value<std::int32_t>(boxed) : 0;
        }
    } catch (...) {
        snapshot.valid = false;
    }
    return snapshot;
}

void TrySkipBossStory(Context& c, Runtime& r, int storyId) {
    if (storyId <= 0) return;
    try {
        const Method* getMgr = r.TryMethod(kWorldClass, "get_StoryMgr", "@ref", {}, true);
        Object* mgr = getMgr ? r.Invoke(getMgr) : nullptr;
        if (mgr == nullptr) return;
        auto* mgrClass = r.Api().v1.il2cpp_object_get_class(mgr);
        // StoryTools uses the PageStory skip path as the proven route and calls
        // it repeatedly until the story stops. Do not stop after the first
        // manager.SkipStory() result: 0.22.0 showed that the manager call can
        // return true without actually ending the page.
        Object* page = nullptr;
        if (const Method* getPage = r.TryMethod(mgrClass, "GetPageStory", "@ref", {}, true)) {
            page = r.Invoke(getPage);
        }
        if (page == nullptr) {
            if (c.storyPageId != storyId || c.storyPageReady) {
                c.storyPageId = storyId;
                c.storyPageReady = false;
                c.storyPageCanSkip = false;
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss story page id=" + std::to_string(storyId) + " none");
            }
        } else {
            auto* pageClass = r.Api().v1.il2cpp_object_get_class(page);
            bool canSkip = false;
            if (const Method* can = r.TryMethod(pageClass, "get_canSkip", "System.Boolean")) {
                auto* boxed = r.Invoke(can, page);
                canSkip = boxed != nullptr && r.Value<bool>(boxed);
            }
            if (c.storyPageId != storyId || !c.storyPageReady ||
                c.storyPageCanSkip != canSkip) {
                c.storyPageId = storyId;
                c.storyPageReady = true;
                c.storyPageCanSkip = canSkip;
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss story page id=" + std::to_string(storyId) + " canSkip=" +
                        (canSkip ? "1" : "0"));
            }
            if (canSkip) {
                if (const Method* redirect = r.TryMethod(mgrClass, "TryRedirectSkipAction",
                        "System.Boolean")) {
                    auto* boxed = r.Invoke(redirect, mgr);
                    if (boxed != nullptr && r.Value<bool>(boxed)) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "boss story skip id=" + std::to_string(storyId) + " via=redirect");
                        return;
                    }
                }
                if (const Method* skip = r.TryMethod(pageClass, "SkipCurrentStory",
                        "System.Void")) {
                    r.Invoke(skip, page);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        "boss story skip id=" + std::to_string(storyId) + " via=page");
                    return;
                }
            }
        }
        if (c.storyManagerSkipTried != storyId) {
            c.storyManagerSkipTried = storyId;
            if (const Method* skip = r.TryMethod(mgrClass, "SkipStory", "System.Boolean")) {
                auto* boxed = r.Invoke(skip, mgr);
                const bool ok = boxed != nullptr && r.Value<bool>(boxed);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss story manager skip id=" + std::to_string(storyId) +
                        " result=" + (ok ? "1" : "0"));
            }
        }
    } catch (...) {}
}

void RefreshStoryState(Context& c, Runtime& r, Clock::time_point now) {
    if (now < c.storyProbeAt) return;
    c.storyProbeAt = now + std::chrono::milliseconds(500);
    const auto snapshot = ReadStorySnapshot(r);
    c.storyPlaying = snapshot.valid && snapshot.playing;
    const std::string text = snapshot.valid
        ? "boss story playing=" + std::to_string(snapshot.playing ? 1 : 0) +
              " id=" + std::to_string(snapshot.storyId)
        : "boss story unavailable";
    if (snapshot.valid && snapshot.playing && snapshot.storyId > 0)
        TrySkipBossStory(c, r, snapshot.storyId);
    if (text == c.lastStoryState) return;
    c.lastStoryState = text;
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, text);
}

bool ProbeStoryTable(Context& c, Runtime& r) {
    try {
        auto* tableClass = r.Class("Azur.Gameplay.Table.TDStoryTable");
        if (tableClass == nullptr) return false;
        const Method* get = r.TryMethod(tableClass, "GetData", "Azur.Gameplay.Table.TDStory",
            {"System.Int32"}, true);
        if (get == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "story probe: TDStoryTable.GetData missing");
            return false;
        }
        int rows = 0;
        for (const int id : {6110003, 6110004, 6110005}) {
            int arg = id;
            auto* row = r.Invoke(get, nullptr, {&arg});
            if (row == nullptr) continue;
            ++rows;
            auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
            const auto readInt = [&](const char* name) {
                if (const Method* m = r.TryMethod(rowClass, name, "System.Int32")) {
                    auto* boxed = r.Invoke(m, row);
                    if (boxed != nullptr) return r.Value<std::int32_t>(boxed);
                }
                return -9999;
            };
            std::string storyName = "?";
            if (const Method* nameMethod = r.TryMethod(rowClass, "get_storyName", "@ref")) {
                Object* textObject = r.Invoke(nameMethod, row);
                if (textObject != nullptr) {
                    const auto text = r.View().ReadString(textObject, 128);
                    if (text) storyName = *text;
                }
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "story probe id=" + std::to_string(id) +
                    " rowId=" + std::to_string(readInt("get_id")) +
                    " type=" + std::to_string(readInt("get_storyType")) +
                    " isSkip=" + std::to_string(readInt("get_isSkip")) +
                    " isRepeat=" + std::to_string(readInt("get_isRepeat")) +
                    " hideStoryUI=" + std::to_string(readInt("get_hideStoryUI")) +
                    " hideHud=" + std::to_string(readInt("get_hideHud")) +
                    " isAuto=" + std::to_string(readInt("get_isAuto")) +
                    " prepareType=" + std::to_string(readInt("get_prepareType")) +
                    " mapId=" + std::to_string(readInt("get_mapId")) +
                    " name=" + storyName);
        }
        if (rows > 0) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "story probe rows=" + std::to_string(rows));
            return true;
        }
        return false;
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("story probe exception: ") + error.what());
        return false;
    } catch (...) {
        return false;
    }
}

// Boss category entry probe. WorldInteractObject.GetInteractType() and
// GetWorldPosition() are dumped in docs/IL2CPP导出/probe_InteractType.txt and
// probe_WorldInteractObject.txt. Only an explicit enterBossField interact is
// triggered; WorldBossChestAction and HitCollection are deliberately excluded.
bool TryBossFieldInteractAt(Context& c, Runtime& r, double x, double z, bool trigger) {
    try {
        const Method* getMgr = r.TryMethod(kWorldClass, "get_InteractMgr", "@ref", {}, true);
        Object* mgr = getMgr ? r.Invoke(getMgr) : nullptr;
        if (mgr == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss field: manager null");
            return false;
        }
        const auto& v = r.Api().v1;
        auto* mgrClass = v.il2cpp_object_get_class(mgr);
        auto* field = v.il2cpp_class_get_field_from_name(mgrClass, "m_PendingReleaseInteracts");
        if (field == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss field: list field missing");
            return false;
        }
        auto* listClass = r.Api().il2cpp_class_from_type(v.il2cpp_field_get_type(field));
        Object* list = r.New(listClass);
        const Method* all = r.TryMethod(mgrClass, "GetAllWorldInteracts", "System.Void",
            {"System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&"});
        if (all == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss field: GetAllWorldInteracts missing");
            return false;
        }
        r.Invoke(all, mgr, {&list});
        const auto items = r.Items(list);
        int wantedType = -1;
        try {
            wantedType = r.Enum("Azur.Gameplay.World.WorldInteract.InteractType", "enterBossField");
        } catch (...) {}
        Object* best = nullptr;
        double bestDistance = 1e18;
        std::string bestAction = "none";
        int bestType = -1;
        double nearestAny = 1e18;
        std::string nearestAction = "none";
        int nearestType = -1;
        for (auto* item : items) {
            auto* objectClass = v.il2cpp_object_get_class(item);
            Vector3 point{};
            bool hasPoint = false;
            if (const Method* getPos = r.TryMethod(objectClass, "GetWorldPosition",
                    "UnityEngine.Vector3")) {
                auto* boxed = r.Invoke(getPos, item);
                if (boxed != nullptr) {
                    point = r.Value<Vector3>(boxed, "UnityEngine.Vector3");
                    hasPoint = true;
                }
            }
            if (!hasPoint) {
                if (const Method* getData = r.TryMethod(objectClass, "GetData", "@ref")) {
                    Object* data = r.Invoke(getData, item);
                    if (data != nullptr) {
                        point = r.Read<Vector3>(data, "hostPosition", "UnityEngine.Vector3");
                        hasPoint = true;
                    }
                }
            }
            if (!hasPoint) continue;
            int type = -1;
            if (const Method* getType = r.TryMethod(objectClass, "GetInteractType",
                    "Azur.Gameplay.World.WorldInteract.InteractType")) {
                auto* boxed = r.Invoke(getType, item);
                if (boxed != nullptr)
                    type = r.Value<std::int32_t>(boxed,
                        "Azur.Gameplay.World.WorldInteract.InteractType");
            }
            std::string actionName = "none";
            if (const Method* getAction = r.TryMethod(objectClass, "GetAction", "@ref")) {
                Object* action = r.Invoke(getAction, item);
                if (action != nullptr) {
                    if (const char* name =
                            r.Api().il2cpp_class_get_name(v.il2cpp_object_get_class(action)))
                        actionName = name;
                }
            }
            const double dx = point.x - x;
            const double dz = point.z - z;
            const double distance = std::sqrt(dx * dx + dz * dz);
            if (distance < nearestAny) {
                nearestAny = distance;
                nearestAction = actionName;
                nearestType = type;
            }
            const bool isField = actionName.find("EnterBossField") != std::string::npos ||
                (wantedType >= 0 && type == wantedType);
            if (isField && distance < bestDistance) {
                bestDistance = distance;
                best = item;
                bestAction = actionName;
                bestType = type;
            }
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss field probe pos=" + std::to_string(x) + "," + std::to_string(z) +
                " count=" + std::to_string(items.size()) +
                " nearest=" + (nearestAny >= 1e17 ? "none" : std::to_string(nearestAny)) +
                " nearestAction=" + nearestAction +
                " nearestType=" + std::to_string(nearestType) +
                " field=" + (best == nullptr ? "none" :
                    std::to_string(bestDistance) + " " + bestAction + " t" +
                        std::to_string(bestType)));
        if (!trigger || best == nullptr || bestDistance > 60.0) return false;
        auto* objectClass = v.il2cpp_object_get_class(best);
        const Method* invoke = r.TryMethod(objectClass, "TriggerInteract", "System.Void",
            {"Azur.Gameplay.World.WorldInteract.PlayerInteractStatus"});
        if (invoke == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss field: TriggerInteract missing");
            return false;
        }
        int status = r.Enum("Azur.Gameplay.World.WorldInteract.PlayerInteractStatus", "Default");
        r.Invoke(invoke, best, {&status});
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss field interact triggered dist=" + std::to_string(bestDistance) +
                " action=" + bestAction + " type=" + std::to_string(bestType));
        return true;
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("boss field exception: ") + error.what());
        return false;
    } catch (...) {
        return false;
    }
}

Settings StageSettings(const Settings& s, int stage) {
    Settings value = s;
    value.ordinary = stage == 0 ? s.ordinary : 0;
    value.elite = stage == 1 ? s.elite : 0;
    value.boss = stage == 2 ? s.boss : 0;
    value.weekly = stage == 3 ? s.weekly : 0;
    return value;
}

int FirstStage(const Settings& s) {
    for (int stage = 0; stage < 4; ++stage) {
        const bool enabled = stage == 0 ? s.ordinary != 0 :
            stage == 1 ? s.elite != 0 :
            stage == 2 ? s.boss != 0 : s.weekly != 0;
        if (enabled) return stage;
    }
    return 4;
}

int NextStage(const Settings& s, int after) {
    for (int stage = after + 1; stage < 4; ++stage) {
        const bool enabled = stage == 0 ? s.ordinary != 0 :
            stage == 1 ? s.elite != 0 :
            stage == 2 ? s.boss != 0 : s.weekly != 0;
        if (enabled) return stage;
    }
    return 4;
}

bool BeginOrdinaryRestore(Context& c, Runtime& runtime,
                          const CabbirdUnityPlayerSnapshotV1& player,
                          Clock::time_point now) {
    if (!c.ordinarySnapshotValid) return false;
    // Use the live player snapshot, but restore the saved pre-ordinary where
    // possible. AOI scale and centre are restored synchronously.
    c.stageOrdinary = false;
    c.aoiTargetValid = false;
    c.aoiPending = false;
    RestoreAoiScale(c, runtime);
    MoveAoi(c, runtime, c.ordinarySnapshotPos[0], c.ordinarySnapshotPos[1],
        c.ordinarySnapshotPos[2]);
    if (!PlayerValid(player) || c.teleport == nullptr ||
        c.teleport->state == nullptr || c.teleport->teleport == nullptr) {
        c.ordinarySnapshotValid = false;
        return false;
    }
    const double dx = player.position[0] - c.ordinarySnapshotPos[0];
    const double dy = player.position[1] - c.ordinarySnapshotPos[1];
    const double dz = player.position[2] - c.ordinarySnapshotPos[2];
    if (dx * dx + dy * dy + dz * dz <= 0.25) {
        c.ordinarySnapshotValid = false;
        return false;
    }
    CabbirdUnityPlayerWriteResultV1 before{sizeof(before)};
    c.restoreBaseline = Succeeded(c.teleport->state(c.teleport->user, &before))
        ? before.request_sequence : 0;
    c.restoreEntity = player.entity_id;
    c.restoreTarget[0] = c.ordinarySnapshotPos[0];
    c.restoreTarget[1] = c.ordinarySnapshotPos[1];
    c.restoreTarget[2] = c.ordinarySnapshotPos[2];
    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
    request.entity_id = player.entity_id;
    request.position[0] = c.restoreTarget[0];
    request.position[1] = c.restoreTarget[1];
    request.position[2] = c.restoreTarget[2];
    if (!Succeeded(c.teleport->teleport(c.teleport->user, &request))) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            "ordinary restore teleport rejected");
        c.ordinarySnapshotValid = false;
        return false;
    }
    c.restoreActive = true;
    c.restoreDeadline = now + std::chrono::seconds(6);
    c.phase = Phase::Restore;
    c.current = "restoring ordinary position";
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "ordinary restore teleport to " + std::to_string(c.restoreTarget[0]) + "," +
            std::to_string(c.restoreTarget[1]) + "," +
            std::to_string(c.restoreTarget[2]));
    return true;
}

void AdvanceStage(Context& c, Runtime& runtime, const Settings& s,
                  const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    if (s.routeMode != 0) {
        FinishScene(c, runtime, s, now);
        return;
    }
    if (c.mapStage == 0) {
        if (c.ordinarySnapshotValid &&
            BeginOrdinaryRestore(c, runtime, player, now))
            return;
        c.stageOrdinary = false;
    }
    const int next = NextStage(s, c.mapStage);
    if (next >= 4) {
        FinishScene(c, runtime, s, now);
        return;
    }
    StartStage(c, runtime, s, player, now, c.routeScene, next);
}

void StartStage(Context& c, Runtime& runtime, const Settings& s,
                const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now,
                int scene, int stage) {
    c.routeScene = scene;
    c.mapStage = stage;
    c.stageOrdinary = stage == 0;
    if (stage == 0) {
        // A fresh ordinary sweep starts with a fresh variety census.
        c.sweepSeen.clear();
        c.sweepVariants.clear();
        c.lateFlipLogs = 0;
        c.firstSeen.clear();
        c.seenVariant.clear();
        c.variantSkippedIds.clear();
        c.settleSkipped = 0;
        c.ordinarySnapshotValid = PlayerValid(player);
        if (c.ordinarySnapshotValid) {
            c.ordinarySnapshotPos[0] = player.position[0];
            c.ordinarySnapshotPos[1] = player.position[1];
            c.ordinarySnapshotPos[2] = player.position[2];
        }
        const float ordinaryScale = OrdinaryAoiScale(s);
        if (s.ordinary != 0 && ordinaryScale != 1.f && !c.aoiScaleApplied) {
            ApplyAoiScale(c, runtime, ordinaryScale);
            if (kLegacyOrdinarySweep && s.aoiScale > ordinaryScale)
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "legacy ordinary AOI scale=" + std::to_string(ordinaryScale) +
                        " (setting capped from " + std::to_string(s.aoiScale) + ")");
        }
        if (s.ordinary != 0 && s.aoiScan != 0)
            ReadAoiCoverage(c, runtime);
    }
    c.route.clear();
    c.aoiCandidates.clear();
    c.aoiPlannedCoverage = 0.0;
    c.aoiMeasuredCoverage = 0.0;
    c.aoiEmptyCenters = 0;
    c.aoiStaticPass = 0;
    c.aoiStaticPassKillsStart = c.kills.load(std::memory_order_relaxed);
    c.aoiMainSweepDone = false;
    c.aoiSupplementActive = false;
    c.aoiSupplementCenters = 0;
    c.aoiSupplementZero = 0;
    c.aoiSupplementSkipped.clear();
    c.groupsDone = 0;
    c.cursor = 0;
    const Settings stageS = StageSettings(s, stage);
    int groupCount = 0;
    if (stage == 0) {
        if (s.aoiScan != 0 && s.ordinary != 0) {
            WorldView view;
            std::string detail;
            if (OpenWorld(runtime, view, detail)) {
                auto sweep = BuildSnapshotSweepRoute(c, runtime, view, scene,
                    c.aoiCoverageRadius > 0 ? static_cast<double>(c.aoiCoverageRadius) : 0.0);
                if (!sweep.empty()) {
                    c.route = std::move(sweep);
                    c.lastSource = 0;
                    groupCount = static_cast<int>(c.route.size());
                }
            }
        }
        if (c.route.empty()) {
            auto groups = CollectGroups(c, scene, stageS);
            groupCount = static_cast<int>(groups.size());
            c.route = ClusterRoute(groups, scene, s.clusterRadius, player);
        }
    } else {
        c.route = BuildLiveBossRoute(c, runtime, scene, stageS, player);
        if (c.route.empty() && !c.liveBossDataOk)
            c.route = BuildBossRoute(c, scene, stageS, player);
        groupCount = static_cast<int>(c.route.size());
        c.lastSource = 0;
    }
    if (c.route.empty()) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "stage " + std::to_string(stage) + " scene " + std::to_string(scene) +
                " has no route; advancing");
        AdvanceStage(c, runtime, s, player, now);
        return;
    }
    c.current = "scene " + std::to_string(scene) + " stage " + std::to_string(stage) +
        " routes " + std::to_string(c.route.size()) + " groups " +
        std::to_string(groupCount);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "stage " + std::to_string(stage) + " scene " + std::to_string(scene) +
            " routes=" + std::to_string(c.route.size()) + " groups=" +
            std::to_string(groupCount));
    if (!StartCurrent(c, s, player, now))
        RouteExhausted(c, runtime, s, player, now);
}

void StartScene(Context& c, Runtime& runtime, const Settings& s,
                const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now, int scene) {
    c.routeScene = scene;
    c.sweepPositions.clear();
    c.aoiCandidates.clear();
    c.aoiPlannedCoverage = 0.0;
    c.aoiMeasuredCoverage = 0.0;
    c.aoiEmptyCenters = 0;
    c.aoiMainSweepDone = false;
    c.aoiSupplementActive = false;
    c.aoiSupplementCenters = 0;
    c.aoiSupplementZero = 0;
    c.aoiSupplementSkipped.clear();
    if (s.routeMode == 0) {
        const int first = FirstStage(s);
        if (first >= 4) {
            const auto hint = EmptyRouteHint(c, s);
            c.current = hint;
            ReportError(c, hint);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, hint);
            c.running.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            return;
        }
        StartStage(c, runtime, s, player, now, scene, first);
        return;
    }
    c.mapStage = 4;
    c.stageOrdinary = true;
    int groupCount{};
    c.route = RouteModeRoute(c, runtime, s, player);
    groupCount = static_cast<int>(c.route.size());
    c.lastSource = 0;
    c.groupsDone = 0;
    c.cursor = 0;
    if (c.route.empty()) {
        bool anyTargets = false;
        for (const int selected : SelectedScenes(s))
            if (SceneHasTargets(c, selected, s)) anyTargets = true;
        if (!anyTargets) {
            const auto hint = EmptyRouteHint(c, s);
            c.current = hint;
            ReportError(c, hint);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, hint);
            c.running.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            return;
        }
        FinishScene(c, runtime, s, now);
        return;
    }
    c.current = "scene " + std::to_string(scene) + " routes " + std::to_string(c.route.size()) +
        " groups " + std::to_string(groupCount);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "route scene " + std::to_string(scene) + " mode=" +
            (s.routeMode == 1 ? "route" : "full") + " source=" +
            (c.lastSource == 1 ? "runtime" : "static") + " groups=" + std::to_string(groupCount) +
            " visits=" + std::to_string(c.route.size()));
    if (c.liveBossDataOk && c.route.empty()) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "live boss data ok; skip scene " + std::to_string(scene));
    }
    if (!StartCurrent(c, s, player, now)) RouteExhausted(c, runtime, s, player, now);
}

void TickRestore(Context& c, Runtime& runtime, const Settings& s,
                 const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    if (!c.restoreActive) {
        c.ordinarySnapshotValid = false;
        c.stageOrdinary = false;
        AdvanceStage(c, runtime, s, player, now);
        return;
    }
    bool done = false;
    bool ok = false;
    CabbirdUnityPlayerWriteResultV1 state{sizeof(state)};
    if (c.teleport != nullptr && c.teleport->state != nullptr &&
        Succeeded(c.teleport->state(c.teleport->user, &state)) &&
        state.request_sequence != c.restoreBaseline &&
        state.entity_id == c.restoreEntity) {
        done = true;
        ok = state.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK;
    }
    if (!done && now >= c.restoreDeadline) done = true;
    if (!done) return;
    c.restoreActive = false;
    c.ordinarySnapshotValid = false;
    c.stageOrdinary = false;
    if (!ok)
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            "ordinary restore teleport did not confirm; continuing");
    AdvanceStage(c, runtime, s, player, now);
}

// ---------------------------------------------------------------------------
// State machine
// ---------------------------------------------------------------------------

void TickScan(Context& c, Runtime& runtime, const Settings& s,
              const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    WorldView view;
    std::string detail;
    if (!OpenWorld(runtime, view, detail)) {
        ReportError(c, "game world unavailable: " + detail);
        c.nextScan = now + std::chrono::seconds(2);
        return;
    }
    const int scene = CurrentScene(runtime, view);
    c.currentScene = scene;
    const auto selected = SelectedScenes(s);
    if (selected.empty()) {
        ReportError(c, "no sweep map is selected");
        c.running.store(false);
        c.phase = Phase::Idle;
        return;
    }
    if (c.loopStartScene == 0) {
        c.loopStartScene = SelectedScene(s, scene) ? scene : selected.front();
    }
    if (c.roundStarted == Clock::time_point{}) c.roundStarted = now;
    if (!SelectedScene(s, scene)) {
        if (c.done[0] && c.done[1]) {
            ReportError(c, "controlling hero is not on a sweep map");
            c.running.store(false);
            c.phase = Phase::Idle;
            return;
        }
        BeginSwitch(c, selected.front(), now);
        return;
    }
    if (!ScenePrepared(runtime, view)) {
        c.current = "loading scene " + std::to_string(scene);
        c.nextScan = now + std::chrono::seconds(1);
        return;
    }
    if (!c.enumLogged) {
        c.enumLogged = true;
        const auto value = [&](const char* type, const char* name) {
            try { return std::to_string(runtime.Enum(type, name)); }
            catch (...) { return std::string("?"); }
        };
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "enum EEntityType Monster=" + value(kEntityType, "Monster") + " KiboMonster=" +
                value(kEntityType, "KiboMonster") + " KiBoMonster=" +
                value(kEntityType, "KiBoMonster") + " KiboBoss=" +
                value(kEntityType, "KiboBoss") + " KiBoBoss=" +
                value(kEntityType, "KiBoBoss"));
    }
    c.runtimePets.clear();
    c.runtimeDetail.clear();
    std::vector<RuntimePet> pets;
    c.runtimeOk = ReadRuntimePetList(runtime, view, pets, c.runtimeDetail);
    c.runtimePets = std::move(pets);
    c.runtimeScenePets = 0;
    if (c.runtimeOk) {
        for (const auto& pet : c.runtimePets)
            if ((pet.mapId == 0 || pet.mapId == scene) && pet.hasPosition) ++c.runtimeScenePets;
    }
    if (c.runtimeScenePets == 0) c.lastSource = 0;
    if (s.createEntities != 0 && !c.snapshotAttempted) {
        c.snapshotAttempted = true;
        TrySnapshotCreate(c, runtime, view, scene, s);
    }
    if ((s.planACreate != 0 || s.planATestOnly != 0) && !c.planAAttempted) {
        c.planAAttempted = true;
        TryPlanACreate(c, runtime, view, scene, now);
    }
    if (s.planATestOnly != 0 && (c.planAItemPending || c.planAEntityPending)) return;
    if (s.planATestOnly != 0) {
        c.running.store(false, std::memory_order_release);
        c.phase = Phase::Idle;
        c.current = "planA test done";
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA test finished, loop stopped");
        return;
    }
    {
        std::string line = "scan scene " + std::to_string(scene) + " runtime=" +
            (c.runtimeOk ? "ok" : "fail") + " pets=" + std::to_string(c.runtimePets.size()) +
            " usable=" + std::to_string(c.runtimeScenePets);
        if (!c.runtimeDetail.empty()) line += " detail=" + c.runtimeDetail;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, line);
    }
    StartScene(c, runtime, s, player, now, scene);
}

Object* ControllingMoveNetwork(Runtime& r) {
    const Method* control = r.TryMethod(kManager, "get_ControllingEntity", kHandle, {}, true);
    Object* handle = control ? r.Invoke(control) : nullptr;
    if (handle == nullptr) return nullptr;
    auto* handleClass = r.Api().v1.il2cpp_object_get_class(handle);
    const Method* entityMethod = r.TryMethod(handleClass, "get_entity", "@ref", {});
    Object* entity = entityMethod ? r.Invoke(entityMethod, handle) : nullptr;
    if (entity == nullptr) return nullptr;
    const Method* networkMethod = r.TryMethod(r.Api().v1.il2cpp_object_get_class(entity),
        "get_moveNetwork", "@ref", {});
    return networkMethod ? r.Invoke(networkMethod, entity) : nullptr;
}

void RefreshPresenceUuid(Context& c, Runtime& r) {
    try {
        // MoveItem.uuid is the controlled entity UUID, not MoveNetwork.UUID
        // (which is a connection/agent id on this build).
        if (const Method* control = r.TryMethod(kManager, "get_ControllingEntity",
                kHandle, {}, true)) {
            if (Object* handle = r.Invoke(control)) {
                auto* handleClass = r.Api().v1.il2cpp_object_get_class(handle);
                if (const Method* entityMethod = r.TryMethod(handleClass, "get_entity",
                        "@ref", {})) {
                    if (Object* entity = r.Invoke(entityMethod, handle)) {
                        if (Object* data = r.Ref(entity, "data", "@ref")) {
                            if (auto* field = r.TryField(
                                    r.Api().v1.il2cpp_object_get_class(data), "UUID",
                                    "System.UInt64")) {
                                const auto uuid = r.Read<std::uint64_t>(data, field);
                                if (uuid != 0) {
                                    c.presenceUuid.store(uuid);
                                    return;
                                }
                            }
                        }
                    }
                }
            }
        }
        Object* network = ControllingMoveNetwork(r);
        if (network == nullptr) return;
        const Method* getUuid = r.TryMethod(r.Api().v1.il2cpp_object_get_class(network),
            "get_UUID", "System.UInt64");
        if (getUuid == nullptr) return;
        if (auto* boxed = r.Invoke(getUuid, network))
            c.presenceUuid.store(r.Value<std::uint64_t>(boxed));
    } catch (...) {}
}

void SetPresenceTarget(Context& c, Runtime& r, double x, double y, double z) {
    try {
        const Method* toServer = r.TryMethod("ProtoHelper", "ToServerPos",
            "Protocal.Cs.Position", {"UnityEngine.Vector3"}, true);
        if (toServer == nullptr) return;
        Vector3 p{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        auto* pos = r.Invoke(toServer, nullptr, {&p});
        if (pos == nullptr) return;
        auto* cls = r.Api().v1.il2cpp_object_get_class(pos);
        const char* names[]{"get_x", "get_y", "get_z"};
        for (int axis = 0; axis < 3; ++axis) {
            const Method* get = r.TryMethod(cls, names[axis], "System.Int32", {});
            if (get == nullptr) continue;
            auto* boxed = r.Invoke(get, pos);
            if (boxed != nullptr) c.presenceTarget[axis].store(r.Value<std::int32_t>(boxed));
        }
        c.presenceTargetValid.store(true);
    } catch (...) {}
}

void PulsePresence(Context& c, Runtime& r) {
    try {
        Object* network = ControllingMoveNetwork(r);
        if (network == nullptr) return;
        if (const Method* getUuid = r.TryMethod(r.Api().v1.il2cpp_object_get_class(network),
                "get_UUID", "System.UInt64"))
            if (auto* boxed = r.Invoke(getUuid, network))
                c.presenceUuid.store(r.Value<std::uint64_t>(boxed));
        if (const Method* force = r.TryMethod(r.Api().v1.il2cpp_object_get_class(network),
                "ForceSyncMove", "System.Void", {}))
            (void)force;
        // SpecialKiboMarkers' verified trigger: MarkDirty + StateUpdateService
        // RequestUpdate lets the game build and send the StateUpdate itself.
        if (const Method* mark = r.TryMethod(r.Api().v1.il2cpp_object_get_class(network),
                "MarkDirty", "System.Void", {}))
            r.Invoke(mark, network);
        auto* proxyClass = r.Class("ServiceProxy");
        const Method* instance = proxyClass ? r.TryMethod(proxyClass, "get_Instance", "@ref", {}, true) : nullptr;
        Object* proxy = instance ? r.Invoke(instance) : nullptr;
        if (proxy != nullptr) {
            if (auto* services = r.Ref(proxy, "m_ServiceData", "@ref")) {
                auto* dictClass = r.Api().v1.il2cpp_object_get_class(services);
                auto* serviceClass = r.Class("StateUpdateService");
                const Method* getItem = r.TryMethod(dictClass, "get_Item", "@ref",
                    {"System.Type"});
                Object* service = nullptr;
                if (getItem != nullptr && serviceClass != nullptr) {
                    Object* type = r.SystemType(serviceClass);
                    if (type != nullptr) service = r.Invoke(getItem, services, {&type});
                }
                if (service != nullptr) {
                    const Method* request = r.TryMethod(
                        r.Api().v1.il2cpp_object_get_class(proxy), "RequestUpdate",
                        "System.Void", {"IServiceUpdate"});
                    if (request != nullptr) r.Invoke(request, proxy, {&service});
                }
            }
        }
    } catch (...) {}
}

// Ordinary AOI scanning uses the same no-teleport mechanism as
// SpecialKiboMarkers: move only the server-side position carried by the game's
// StateUpdate, and move the local AOI window at the same time. The player's
// Transform and camera stay at the real position.
void BeginPresenceScan(Context& c, Runtime& r, double x, double y, double z,
                       Clock::time_point now) {
    SetPresenceTarget(c, r, x, y, z);
    c.presenceScanActive = true;
    c.presenceScanRewritesStart = c.presenceRewrites.load(std::memory_order_relaxed);
    c.presenceScanPulses = 0;
    c.presenceScanRetryAt = now + std::chrono::seconds(1);
    PulsePresence(c, r);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "presence scan center=" + std::to_string(x) + "," + std::to_string(z) +
            " hook=" + (c.presenceHookActive.load() ? "active" : "inactive"));
}

void MaintainPresenceScan(Context& c, Runtime& r, Clock::time_point now) {
    if (!c.presenceScanActive) return;
    if (c.presenceRewrites.load(std::memory_order_relaxed) != c.presenceScanRewritesStart) return;
    if (now < c.presenceScanRetryAt) return;
    if (c.presenceScanPulses >= 12) return;
    ++c.presenceScanPulses;
    c.presenceScanRetryAt = now + std::chrono::seconds(1);
    PulsePresence(c, r);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "presence scan retry=" + std::to_string(c.presenceScanPulses) +
            " stateUpdates=" + std::to_string(c.stateUpdatePackets.load()) +
            " rewrites=" + std::to_string(c.presenceRewrites.load()) +
            " hook=" + (c.presenceHookActive.load() ? "active" : "inactive"));
}

void RestorePresenceScan(Context& c, Runtime& r) {
    if (!c.presenceScanActive) return;
    c.presenceScanActive = false;
    c.presenceTargetValid.store(false, std::memory_order_release);
    const auto written = c.presenceRewrites.load(std::memory_order_relaxed) -
        c.presenceScanRewritesStart;
    PulsePresence(c, r);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "presence scan restore rewrites=" + std::to_string(written) +
            " retries=" + std::to_string(c.presenceScanPulses));
}

void SendPresenceMove(Context& c, Runtime& r, double x, double y, double z,
                      double vx, double vz, std::uint64_t timestamp) {
    try {
        Object* network = ControllingMoveNetwork(r);
        if (network == nullptr) return;
        Object* state = r.New("Protocal.Cs.StateUpdate");
        Object* move = r.New("Protocal.Cs.MoveMsg");
        Object* item = r.New("Protocal.Cs.MoveItem");
        Object* info = r.New("Protocal.Cs.MoveInfo");
        if (!state || !move || !item || !info) return;
        if (const Method* fill = r.TryMethod("Lens.Gameplay.Modules.BigWorld.Service.MoveNetwork",
                "FillMoveInfo", "System.Void", {"Protocal.Cs.MoveInfo"}))
            r.Invoke(fill, network, {&info});
        const Method* toServer = r.TryMethod("ProtoHelper", "ToServerPos",
            "Protocal.Cs.Position", {"UnityEngine.Vector3"}, true);
        if (toServer == nullptr) return;
        Vector3 p{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        Object* pos = r.Invoke(toServer, nullptr, {&p});
        Vector3 v{static_cast<float>(vx), 0.f, static_cast<float>(vz)};
        Object* vel = r.Invoke(toServer, nullptr, {&v});
        if (!pos || !vel) return;
        auto set = [&](const char* name, const char* type, void* value) {
            if (const Method* method = r.TryMethod(r.Api().v1.il2cpp_object_get_class(info),
                    name, "System.Void", {type}))
                r.Invoke(method, info, {value});
        };
        set("set_pos", "Protocal.Cs.Position", pos);
        set("set_velocity", "Protocal.Cs.Position", vel);
        set("set_timestamp", "System.UInt64", &timestamp);
        std::uint32_t ground = 1, status = 1;
        const double length = std::sqrt(vx * vx + vz * vz);
        const double yaw = std::atan2(vx, vz);
        std::uint32_t angle = static_cast<std::uint32_t>(
            std::fmod((yaw * 180.0 / 3.141592653589793 + 360.0), 360.0) * 100.0);
        std::uint32_t pitch = 0;
        std::int32_t dirX = length > 0.01 ? static_cast<std::int32_t>(vx / length * 1000.0) : 0;
        std::int32_t dirY = 0;
        std::int32_t dirZ = length > 0.01 ? static_cast<std::int32_t>(vz / length * 1000.0) : 0;
        std::int32_t axisX = 0, axisY = 0;
        set("set_isGround", "System.UInt32", &ground);
        set("set_moveStatus", "System.UInt32", &status);
        set("set_angle", "System.UInt32", &angle);
        set("set_pitch", "System.UInt32", &pitch);
        set("set_dirX", "System.Int32", &dirX);
        set("set_dirY", "System.Int32", &dirY);
        set("set_dirZ", "System.Int32", &dirZ);
        set("set_axisX", "System.Int32", &axisX);
        set("set_axisY", "System.Int32", &axisY);
        if (const Method* setInfo = r.TryMethod(r.Api().v1.il2cpp_object_get_class(item),
                "set_info", "System.Void", {"Protocal.Cs.MoveInfo"}))
            r.Invoke(setInfo, item, {&info});
        std::uint64_t uuid = 0;
        if (const Method* getUuid = r.TryMethod(r.Api().v1.il2cpp_object_get_class(network),
                "get_UUID", "System.UInt64"))
            if (auto* boxed = r.Invoke(getUuid, network)) uuid = r.Value<std::uint64_t>(boxed);
        if (const Method* setUuid = r.TryMethod(r.Api().v1.il2cpp_object_get_class(item),
                "set_uuid", "System.Void", {"System.UInt64"}))
            r.Invoke(setUuid, item, {&uuid});
        if (const Method* getMoves = r.TryMethod(r.Api().v1.il2cpp_object_get_class(move),
                "get_moves", "@ref", {})) {
            Object* moves = r.Invoke(getMoves, move);
            if (const Method* add = r.TryMethod(r.Api().v1.il2cpp_object_get_class(moves),
                    "Add", "System.Void", {"Protocal.Cs.MoveItem"}))
                r.Invoke(add, moves, {&item});
        }
        std::uint32_t mapId = static_cast<std::uint32_t>(c.routeScene);
        if (const Method* setMap = r.TryMethod(r.Api().v1.il2cpp_object_get_class(move),
                "set_mapId", "System.Void", {"System.UInt32"}))
            r.Invoke(setMap, move, {&mapId});
        if (const Method* setMove = r.TryMethod(r.Api().v1.il2cpp_object_get_class(state),
                "set_moveMsg", "System.Void", {"Protocal.Cs.MoveMsg"}))
            r.Invoke(setMove, state, {&move});
        const Method* send = r.TryMethod("Azur.Gameplay.Core.Net.NetManager", "SendMessage",
            "System.Void", {"Protocal.ProtoID.CSProtoIDType", "ProtoBuf.IExtensible",
                "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean",
                "Lens.Framework.Managers.NetChannel"}, true);
        if (send == nullptr) return;
        int code = r.Enum("Protocal.ProtoID.CSProtoIDType", "CSProtoStateUpdate");
        int channel = r.Enum("Lens.Framework.Managers.NetChannel", "Main");
        bool mask = false;
        Object* callback = nullptr;
        r.Invoke(send, nullptr, {&code, state, callback, &mask, &channel});
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "presence send " + std::to_string(x) + "," + std::to_string(z));
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("presence send failed: ") + error.what());
    } catch (...) {}
}

void StartPresence(Context& c, const CabbirdUnityPlayerSnapshotV1& player,
                   const Visit& visit, Clock::time_point now) {
    const double angle = static_cast<double>(std::rand() % 6283) / 1000.0;
    const double radius = 3.0 + static_cast<double>(std::rand() % 400) / 100.0;
    c.presenceFromX = c.presenceX != 0.0 || c.presenceZ != 0.0
        ? c.presenceX : player.position[0];
    c.presenceFromZ = c.presenceX != 0.0 || c.presenceZ != 0.0
        ? c.presenceZ : player.position[2];
    c.presenceX = c.presenceFromX;
    c.presenceZ = c.presenceFromZ;
    c.presenceToX = visit.x + std::cos(angle) * radius;
    c.presenceToZ = visit.z + std::sin(angle) * radius;
    c.presenceTimestamp = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    c.presenceNext = now;
    c.presenceActive = true;
    c.presenceDone = false;
    c.bossRefined = false;
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "presence walk " + std::to_string(c.presenceFromX) + "," +
            std::to_string(c.presenceFromZ) + " -> " + std::to_string(c.presenceToX) + "," +
            std::to_string(c.presenceToZ));
}

bool TickPresence(Context& c, Runtime& r, Clock::time_point now) {
    if (!c.presenceActive) return true;
    if (now < c.presenceNext) return false;
    c.presenceNext = now + std::chrono::milliseconds(100);
    // Presence is a single server-position update, not a simulated walk:
    // GM damage is already out-of-band, so no speed interpolation is needed.
    // Take over position by rewriting the game's own StateUpdate packets.
    // Do not build or send an extra packet here; the game already sends ~1Hz.
    RefreshPresenceUuid(c, r);
    SetPresenceTarget(c, r, c.presenceToX,
        c.route.empty() ? 0.0 : c.route[c.cursor].y, c.presenceToZ);
    // Ask the game to emit one StateUpdate; the MainChannel hook rewrites it.
    if (Object* network = ControllingMoveNetwork(r)) {
        if (const Method* force = r.TryMethod(r.Api().v1.il2cpp_object_get_class(network),
                "ForceSyncMove", "System.Void", {}))
            r.Invoke(force, network);
    }
    c.presenceX = c.presenceToX;
    c.presenceZ = c.presenceToZ;
    c.presenceActive = false;
    return true;
}

void HoldPresence(Context& c, Runtime& r, Clock::time_point now) {
    // The native MoveNetwork already sends StateUpdate at ~1Hz; the hook
    // rewrites those packets. Do not send additional position packets.
    (void)c; (void)r; (void)now;
}

void TickTravel(Context& c, Runtime& runtime, const Settings& s,
                const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    if (c.presenceActive) {
        if (!TickPresence(c, runtime, now)) return;
        c.presenceDone = true;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "presence done packets=" + std::to_string(c.presencePackets.load()) +
                " rewrites=" + std::to_string(c.presenceRewrites.load()));
        c.aoiPending = true;
        c.phase = Phase::Travel;
        return;
    }
    // Make the AOI-scan checkbox apply to an in-flight visit too: turning it on
    // stops a player teleport that has not started AOI work yet, and turning it
    // off turns the pending AOI visit into a normal teleport.
    if (!c.aoiPending && c.travel.active && s.aoiScan != 0 &&
        c.cursor < c.route.size() && !c.route[c.cursor].boss) {
        c.travel.active = false;
        ReleaseHold(c);
        c.aoiPending = true;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI mode enabled mid-travel; switching to AOI scan at the current spot");
    }
    if (c.aoiPending && s.aoiScan == 0 && c.cursor < c.route.size() &&
        !c.route[c.cursor].boss) {
        c.aoiPending = false;
        StartTravel(c, c.route[c.cursor], player, now);
        if (c.travel.active) {
            c.phase = Phase::Travel;
            return;
        }
    }
    if (c.aoiPending) {
        c.aoiPending = false;
        // Single source of truth: AOI mode does not teleport the player.
        c.travel.active = false;
        ReleaseHold(c);
        if (c.cursor < c.route.size()) {
            const auto& visit = c.route[c.cursor];
            constexpr bool kPresenceEnabled = false;
            if (kPresenceEnabled && visit.boss && !c.presenceDone) {
                StartPresence(c, player, visit, now);
                return;
            }
            c.presenceDone = false;
    c.bossRefined = false;
            if (MoveAoi(c, runtime, visit.x, visit.y, visit.z)) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "AOI scan moved to " + std::to_string(visit.x) + "," +
                        std::to_string(visit.z));
                c.visitBoss = false;
                c.visitAoi = true;
                c.aoiTargetLogged = false;
                c.visitStage = visit.stage;
                c.visitKillsStart = c.kills.load(std::memory_order_relaxed);
                c.visitBossKillsStart = c.bossKills.load(std::memory_order_relaxed);
                c.struck.clear();
                c.killedIds.clear();
                c.killedUuids.clear();
                c.aoiTarget = Vector3{static_cast<float>(visit.x), static_cast<float>(visit.y),
                    static_cast<float>(visit.z)};
                c.aoiTargetValid = true;
                c.aoiRefreshAt = now + std::chrono::milliseconds(500);
                c.settleAt = now + std::chrono::milliseconds(500);
                const bool legacyOrdinary = kLegacyOrdinarySweep && !visit.boss;
                // 0.4.9 ordinary fallback: 500 ms settle, 5 s empty timeout,
                // no presence takeover and no supplement. The 0.35.3 12-15 s
                // streaming measurement belongs to the 16x presence experiment.
                const int settleMs = legacyOrdinary ? 5000 : 15000;
                c.aoiLoadUntil = legacyOrdinary ? now : now + std::chrono::seconds(15);
                c.aoiVisitStart = now;
                c.aoiProgressAt = now + std::chrono::seconds(3);
                // Boss visits get a longer window: the boss entity is created
                // by the server, and this run checks whether moving only the
                // AOI window is enough to make it appear and take damage.
                c.settleDeadline = now + std::chrono::milliseconds(settleMs);
                c.killRounds = 0;
                c.emptyRounds = 0;
                if (!legacyOrdinary)
                    BeginPresenceScan(c, runtime, visit.x, visit.y, visit.z, now);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "AOI visit boss=" + std::to_string(visit.boss ? 1 : 0) +
                        " pet=" + std::to_string(visit.petId) +
                        " center=" + std::to_string(visit.x) + "," +
                        std::to_string(visit.z) +
                        " settleMs=" + std::to_string(settleMs));
                c.phase = Phase::Settle;
                return;
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "AOI scan move failed");
        }
        NextVisit(c, runtime, s, player, now);
        return;
    }
    if (!c.travel.active) {
        NextVisit(c, runtime, s, player, now);
        return;
    }
    const int poll = PollTravel(c, now);
    if (poll == 0) return;
    if (poll == 1) {
        c.travel.active = false;
        ReleaseHold(c);
        CabbirdUnityPlayerWriteResultV1 landed{sizeof(landed)};
        if (Succeeded(c.teleport->state(c.teleport->user, &landed)) &&
            landed.request_sequence != 0) {
            const double dx = landed.applied_position[0] - c.travel.target[0];
            const double dy = landed.applied_position[1] - c.travel.target[1];
            const double dz = landed.applied_position[2] - c.travel.target[2];
            const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (distance > 5.0) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "teleport landed " + std::to_string(distance) + " m from the target");
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "teleport target=" + std::to_string(c.travel.target[0]) + "," +
                    std::to_string(c.travel.target[1]) + "," +
                    std::to_string(c.travel.target[2]) + " landed=" +
                    std::to_string(landed.applied_position[0]) + "," +
                    std::to_string(landed.applied_position[1]) + "," +
                    std::to_string(landed.applied_position[2]));
        }
        if (c.cursor < c.route.size()) {
            const auto& visit = c.route[c.cursor];
            c.aoiTarget = Vector3{static_cast<float>(visit.x), static_cast<float>(visit.y),
                static_cast<float>(visit.z)};
            c.aoiTargetValid = true;
            c.aoiRefreshAt = now;
            c.visitBoss = visit.boss;
            c.visitStage = visit.stage;
            c.visitKillsStart = c.kills.load(std::memory_order_relaxed);
                c.visitBossKillsStart = c.bossKills.load(std::memory_order_relaxed);
            c.struck.clear();
            c.killedIds.clear();
            c.killedUuids.clear();
        } else {
            c.visitBoss = false;
            c.visitAoi = false;
        }
        c.phase = Phase::Settle;
        c.settleAt = now + std::chrono::milliseconds(300);
        c.aoiVisitStart = now;
        if (c.visitBoss) {
            // A boss needs its encounter to start: stand in the trigger, let the
            // game play its CG, then strike the entity once it is in battle.
            c.settleDeadline = now + std::chrono::milliseconds(
                static_cast<int>(30000));
        } else {
            c.settleDeadline = now + std::chrono::milliseconds(4000);
        }
        c.killRounds = 0;
        c.emptyRounds = 0;
        return;
    }
    ++c.teleportFailures;
    if (c.teleportFailures <= 10) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            "teleport failed at scene " + std::to_string(c.routeScene) + " spot " +
                std::to_string(c.cursor + 1) + "/" + std::to_string(c.route.size()));
    }
    NextVisit(c, runtime, s, player, now);
}

std::string NearbySummary(Context& c, Runtime& runtime, const CabbirdUnityPlayerSnapshotV1& player) {
    try {
        Access access(runtime, c.bossTable);
        const auto infos = access.Monsters();
        std::string text;
        for (const auto& info : infos) {
            const double dx = info.x - player.position[0];
            const double dz = info.z - player.position[2];
            if (dx * dx + dz * dz > 6400.0) continue;
            if (!text.empty()) text += ' ';
            text += std::to_string(info.petId) + "/t" + std::to_string(info.entityType) +
                "/c" + std::to_string(static_cast<int>(info.category));
            if (info.variant) text += "/v";
        }
        return text.empty() ? "none" : text;
    } catch (...) {
        return "unavailable";
    }
}

// For the AOI-only experiment the player is not at the scanned center, so the
// player-relative NearbySummary is useless. Report what is loaded around the
// AOI center itself and list every non-ordinary candidate.
std::string AoiNearbySummary(Context& c, Runtime& runtime, double x, double z) {
    try {
        Access access(runtime, c.bossTable);
        const auto infos = access.Monsters();
        int nearCount = 0;
        std::string text;
        for (const auto& info : infos) {
            const double dx = info.x - x;
            const double dz = info.z - z;
            const double squared = dx * dx + dz * dz;
            if (squared > 200.0 * 200.0) continue;
            ++nearCount;
            if (info.category == Category::Ordinary) continue;
            if (text.size() > 240) continue;
            if (!text.empty()) text += ' ';
            text += std::to_string(info.petId) + "/c" +
                std::to_string(static_cast<int>(info.category)) + "/d" +
                std::to_string(std::lround(std::sqrt(squared)));
        }
        return "nearAoi=" + std::to_string(nearCount) +
            " specials=" + (text.empty() ? "none" : text);
    } catch (...) {
        return "unavailable";
    }
}

bool CollectLiveEnemyGroups(Runtime& runtime, double centerX, double centerZ,
                            std::vector<LiveEnemyGroup>& groups, int& totalUnits,
                            double& farthest, std::string* error) {
    groups.clear();
    totalUnits = 0;
    farthest = 0.0;
    try {
        auto* worldClass = runtime.Class(kWorldClass);
        const Method* getManager = worldClass
            ? runtime.TryMethod(worldClass, "get_EnemyGroupMgr", "@ref", {}, true) : nullptr;
        if (getManager == nullptr) {
            if (error) *error = "get_EnemyGroupMgr missing";
            return false;
        }
        Object* manager = runtime.Invoke(getManager);
        if (manager == nullptr) {
            if (error) *error = "EnemyGroupManager null";
            return false;
        }
        const auto& v = runtime.Api().v1;
        auto* managerClass = v.il2cpp_object_get_class(manager);
        const Method* getAll = runtime.TryMethod(managerClass,
            "GetAllCreateEnemyGroupUnits", "@ref", {});
        if (getAll == nullptr) {
            if (error) *error = "GetAllCreateEnemyGroupUnits missing";
            return false;
        }
        Object* collection = runtime.Invoke(getAll, manager);
        if (collection == nullptr) return true;
        for (Object* group : runtime.Items(collection)) {
            if (group == nullptr) continue;
            auto* groupClass = v.il2cpp_object_get_class(group);
            int objectId = 0;
            if (const Method* getObjId = runtime.TryMethod(groupClass, "get_ObjID",
                    "System.Int32", {})) {
                auto* boxed = runtime.Invoke(getObjId, group);
                objectId = boxed ? runtime.Value<std::int32_t>(boxed) : 0;
            }
            if (objectId <= 0) continue;
            LiveEnemyGroup entry;
            entry.objectId = objectId;
            const Method* getUnits = runtime.TryMethod(groupClass, "GetEnemyUnitList",
                "@ref", {});
            Object* unitList = getUnits ? runtime.Invoke(getUnits, group) : nullptr;
            if (unitList != nullptr) {
                for (Object* unit : runtime.Items(unitList)) {
                    if (unit == nullptr) continue;
                    auto* unitClass = v.il2cpp_object_get_class(unit);
                    bool alive = true;
                    if (const Method* isAlive = runtime.TryMethod(unitClass, "IsAlive",
                            "System.Boolean", {})) {
                        auto* boxed = runtime.Invoke(isAlive, unit);
                        alive = boxed && runtime.Value<bool>(boxed);
                    }
                    ++entry.units;
                    if (alive) ++entry.aliveUnits;
                    if (const Method* getPos = runtime.TryMethod(unitClass, "GetPosition",
                            "UnityEngine.Vector3", {})) {
                        auto* boxed = runtime.Invoke(getPos, unit);
                        if (boxed != nullptr) {
                            const Vector3 position =
                                runtime.Value<Vector3>(boxed, "UnityEngine.Vector3");
                            if (alive && std::isfinite(position.x) && std::isfinite(position.z)) {
                                entry.x = position.x;
                                entry.z = position.z;
                                const double dx = position.x - centerX;
                                const double dz = position.z - centerZ;
                                farthest = std::max(farthest, std::sqrt(dx * dx + dz * dz));
                            }
                        }
                    }
                }
            }
            totalUnits += entry.units;
            groups.push_back(entry);
        }
        return true;
    } catch (const std::exception& exception) {
        groups.clear();
        totalUnits = 0;
        farthest = 0.0;
        if (error) *error = std::string("exception: ") + exception.what();
        return false;
    } catch (...) {
        groups.clear();
        totalUnits = 0;
        farthest = 0.0;
        if (error) *error = "exception while reading live enemy groups";
        return false;
    }
}

int CountRemainingCandidateGroups(Context& c, Runtime& runtime) {
    try {
        std::vector<LiveEnemyGroup> groups;
        int units = 0;
        double farthest = 0.0;
        std::string error;
        if (!CollectLiveEnemyGroups(runtime, 0.0, 0.0, groups, units, farthest, &error))
            return -1;
        std::set<int> candidates;
        for (const auto& candidate : c.aoiCandidates) candidates.insert(candidate.objectId);
        int remaining = 0;
        for (const auto& group : groups) {
            if (group.aliveUnits > 0 && candidates.count(group.objectId) != 0)
                ++remaining;
        }
        return remaining;
    } catch (...) {
        return -1;
    }
}

// After the AOI-scale main route finishes, find the remaining live candidate
// groups and choose one centre that covers the most of them within the same AOI
// radius. The caller visits one centre at a time and re-reads the live groups;
// this is the supplement sweep (补漏) that catches groups the main route missed.
bool BuildAoiSupplementCenter(Context& c, Runtime& runtime, Visit& visit,
                              int& aliveGroups, int& aliveUnits) {
    aliveGroups = 0;
    aliveUnits = 0;
    try {
        const double coverage = c.aoiPlannedCoverage;
        if (coverage <= 0 || !std::isfinite(coverage)) return false;
        std::vector<LiveEnemyGroup> groups;
        int totalUnits = 0;
        double farthest = 0.0;
        std::string error;
        if (!CollectLiveEnemyGroups(runtime, 0.0, 0.0, groups, totalUnits, farthest, &error))
            return false;
        std::unordered_map<int, const AoiCandidate*> byId;
        byId.reserve(c.aoiCandidates.size());
        for (const auto& candidate : c.aoiCandidates) byId[candidate.objectId] = &candidate;
        struct AliveGroup {
            double x, y, z;
            int units;
        };
        std::vector<AliveGroup> alive;
        for (const auto& group : groups) {
            if (group.aliveUnits <= 0) continue;
            const auto found = byId.find(group.objectId);
            if (found == byId.end()) continue;
            alive.push_back({group.x, found->second->y, group.z, group.aliveUnits});
        }
        aliveGroups = static_cast<int>(alive.size());
        for (const auto& group : alive) aliveUnits += group.units;
        if (alive.empty()) return false;
        const double coverage2 = coverage * coverage;
        int bestGroups = -1;
        int bestUnits = -1;
        std::size_t best = 0;
        bool found = false;
        for (std::size_t i = 0; i < alive.size(); ++i) {
            bool skipped = false;
            for (const auto& blocked : c.aoiSupplementSkipped) {
                const double dx = blocked.first - alive[i].x;
                const double dz = blocked.second - alive[i].z;
                if (dx * dx + dz * dz <= 25.0) { skipped = true; break; }
            }
            if (skipped) continue;
            int coveredGroups = 0;
            int coveredUnits = 0;
            for (const auto& other : alive) {
                const double dx = other.x - alive[i].x;
                const double dz = other.z - alive[i].z;
                if (dx * dx + dz * dz <= coverage2) {
                    ++coveredGroups;
                    coveredUnits += other.units;
                }
            }
            if (coveredGroups > bestGroups ||
                (coveredGroups == bestGroups && coveredUnits > bestUnits)) {
                bestGroups = coveredGroups;
                bestUnits = coveredUnits;
                best = i;
                found = true;
            }
        }
        if (!found) return false;
        visit = Visit{};
        visit.scene = c.routeScene;
        visit.x = static_cast<float>(alive[best].x);
        visit.y = static_cast<float>(alive[best].y);
        visit.z = static_cast<float>(alive[best].z);
        visit.groups = 1;
        visit.stage = Stage::Cluster;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI supplement select center=" + std::to_string(visit.x) + "," +
                std::to_string(visit.z) + " coverage=" + std::to_string(coverage) +
                " aliveGroups=" + std::to_string(aliveGroups) +
                " aliveUnits=" + std::to_string(aliveUnits) +
                " coveredGroups=" + std::to_string(bestGroups) +
                " coveredUnits=" + std::to_string(bestUnits));
        return true;
    } catch (...) {
        return false;
    }
}

bool UpdateAoiRouteAfterVisit(Context& c, Runtime& runtime, const Settings& s) {
    if (c.route.empty() || c.cursor >= c.route.size()) return false;
    const Visit visited = c.route[c.cursor];
    const auto visitKills = c.kills.load(std::memory_order_relaxed) - c.visitKillsStart;
    std::vector<LiveEnemyGroup> remainingGroups;
    int remainingUnits = 0;
    double remainingFarthest = 0.0;
    const bool groupsOk = CollectLiveEnemyGroups(runtime, visited.x, visited.z,
        remainingGroups, remainingUnits, remainingFarthest);
    if (visitKills == 0) ++c.aoiEmptyCenters;
    else c.aoiEmptyCenters = 0;
    if (c.aoiEmptyCenters >= 5) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI route tail cut after 5 zero-kill centers scene=" +
                std::to_string(c.routeScene) +
                " center=" + std::to_string(visited.x) + "," +
                std::to_string(visited.z));
        c.route.clear();
        c.cursor = 0;
        c.aoiCandidates.clear();
        (void)s;
        return true;
    }
    std::set<int> remainingIds;
    if (groupsOk) {
        for (const auto& group : remainingGroups) {
            if (group.aliveUnits > 0) remainingIds.insert(group.objectId);
        }
    }
    // The AOI range probe on 2026-12-16 measured OtherMonster's in-range
    // distance as 55m at scale 1 and 447m at scale 8, matching
    // GetCreateRange(OtherMonster)=56 * AOIRangeScale. The old code took the
    // map-wide loaded-entity farthest distance as coverage, which collapsed
    // the whole-map route after the first point. Keep the measured scale.
    c.aoiMeasuredCoverage = c.aoiPlannedCoverage;
    double coverage = c.aoiPlannedCoverage;
    if (!(coverage > 0.0) || !std::isfinite(coverage)) coverage = 1.0;
    const double coverage2 = coverage * coverage;
    std::vector<AoiCandidate> kept;
    kept.reserve(c.aoiCandidates.size());
    int removedByCoverage = 0;
    int removedByGroup = 0;
    for (const auto& candidate : c.aoiCandidates) {
        const double dx = candidate.x - visited.x;
        const double dy = candidate.y - visited.y;
        const double dz = candidate.z - visited.z;
        const bool covered = dx * dx + dy * dy + dz * dz <= coverage2;
        if (groupsOk && remainingIds.count(candidate.objectId) != 0) {
            kept.push_back(candidate);
            continue;
        }
        if (covered) {
            ++removedByCoverage;
            continue;
        }
        kept.push_back(candidate);
    }
    if (groupsOk) {
        for (int id : remainingIds) {
            bool known = false;
            for (const auto& candidate : c.aoiCandidates) {
                if (candidate.objectId == id) { known = true; break; }
            }
            if (!known) ++removedByGroup;
        }
    }
    c.aoiCandidates = std::move(kept);
    c.route = BuildAoiCenters(c.routeScene, c.aoiCandidates, coverage);
    c.cursor = 0;
    if (c.route.size() > 1) {
        const double dx = c.route.front().x - visited.x;
        const double dz = c.route.front().z - visited.z;
        if (dx * dx + dz * dz <= 25.0) {
            // Do not immediately press the same AOI centre again when another
            // centre is available; otherwise a single target that keeps
            // failing occupies the visit forever and the rest of the route
            // never starts.
            const Visit first = c.route.front();
            c.route.erase(c.route.begin());
            c.route.push_back(first);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI route rotated away from current center=" +
                    std::to_string(visited.x) + "," + std::to_string(visited.z));
        }
    }
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "AOI route update center=" + std::to_string(visited.x) + "," +
            std::to_string(visited.z) +
            " kills=" + std::to_string(visitKills) +
            " preGroups=" + std::to_string(c.aoiVisitGroups) +
            " preUnits=" + std::to_string(c.aoiVisitUnits) +
            " preMatched=" + std::to_string(c.aoiVisitMatched) +
            " preMaxMapDist=" + std::to_string(static_cast<int>(std::lround(c.aoiVisitFarthest))) +
            " groupsOk=" + std::to_string(groupsOk ? 1 : 0) +
            " afterGroups=" + std::to_string(remainingGroups.size()) +
            " afterUnits=" + std::to_string(remainingUnits) +
            " coverage=" + std::to_string(coverage) +
            " candidates=" + std::to_string(c.aoiCandidates.size()) +
            " removedByCoverage=" + std::to_string(removedByCoverage) +
            " removedByGroup=" + std::to_string(removedByGroup) +
            " routes=" + std::to_string(c.route.size()));
    (void)s;
    return true;
}

std::string AoiLoadedExtent(Context& c, Runtime& runtime, double x, double z) {
    try {
        Access access(runtime, c.bossTable);
        const auto infos = access.Monsters();
        int count = 0;
        double farthest = 0.0;
        for (const auto& info : infos) {
            const double dx = info.x - x;
            const double dz = info.z - z;
            const double distance = std::sqrt(dx * dx + dz * dz);
            if (distance > farthest) farthest = distance;
            ++count;
        }
        std::string text = "loaded=" + std::to_string(count) +
            " farthestXZ=" + std::to_string(static_cast<int>(std::lround(farthest)));
        std::vector<LiveEnemyGroup> groups;
        int totalUnits = 0;
        double groupFarthest = 0.0;
        std::string groupError;
        if (CollectLiveEnemyGroups(runtime, x, z, groups, totalUnits, groupFarthest,
                &groupError)) {
            int matched = 0;
            int aliveUnits = 0;
            for (const auto& group : groups) aliveUnits += group.aliveUnits;
            for (const auto& group : groups) {
                for (const auto& candidate : c.aoiCandidates) {
                    if (candidate.objectId == group.objectId) { ++matched; break; }
                }
            }
            c.aoiVisitGroups = static_cast<int>(groups.size());
            c.aoiVisitUnits = totalUnits;
            c.aoiVisitMatched = matched;
            c.aoiVisitGroupsValid = true;
            c.aoiVisitFarthest = std::max(c.aoiVisitFarthest, farthest);
            text += " groupMgrGroups=" + std::to_string(groups.size()) +
                " groupMgrUnits=" + std::to_string(totalUnits) +
                " groupMgrAlive=" + std::to_string(aliveUnits) +
                " matchedCandidates=" + std::to_string(matched) +
                " groupMgrFarthestXZ=" +
                std::to_string(static_cast<int>(std::lround(groupFarthest)));
        } else {
            c.aoiVisitGroupsValid = false;
            text += " groupMgrGroups=unavailable(" + groupError + ")";
        }
        return text;
    } catch (...) {
        return "loaded=?";
    }
}

std::string AoiDebugDesc(Runtime& runtime, const char* typeName) {
    try {
        auto* cls = runtime.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* method = cls
            ? runtime.TryMethod(cls, "GetWorldAOIDebugDesc", "System.String",
                {"Lens.Gameplay.Modules.Azur.EAOICheckType"}, true)
            : nullptr;
        if (method == nullptr) return "missing";
        int type = runtime.Enum("Lens.Gameplay.Modules.Azur.EAOICheckType", typeName);
        auto* boxed = runtime.Invoke(method, nullptr, {&type});
        if (boxed == nullptr) return "null";
        const auto value = runtime.View().ReadString(boxed, 512);
        return value ? *value : "unreadable";
    } catch (...) {
        return "error";
    }
}

void AoiRangeSummary(Context& c, Runtime& runtime, const Vector3& playerPosition,
                     float scale) {
    try {
        ReadAoiCoverage(c, runtime);
        const double x = c.aoiRangeProbeCenter[0];
        const double z = c.aoiRangeProbeCenter[2];
        Access access(runtime, c.bossTable);
        const auto infos = access.Monsters();
        int loaded = 0;
        double farthestLoaded = 0.0;
        for (const auto& info : infos) {
            const double dx = info.x - x;
            const double dz = info.z - z;
            farthestLoaded = std::max(farthestLoaded, std::sqrt(dx * dx + dz * dz));
            ++loaded;
        }
        std::vector<LiveEnemyGroup> groups;
        int units = 0;
        double farthestGroup = 0.0;
        std::string groupError;
        const bool groupsOk = CollectLiveEnemyGroups(runtime, x, z, groups, units,
            farthestGroup, &groupError);
        int itemCount = -1;
        int rangeCheckCount = -1;
        double itemMaxXZ = 0.0;
        double itemP95XZ = 0.0;
        int itemInRange = 0;
        double itemInRangeMaxDist2D = 0.0;
        double itemAllMaxDist2D = 0.0;
        int importantInRange = 0, otherInRange = 0, flyInRange = 0;
        double importantMaxDist2D = 0.0, otherMaxDist2D = 0.0, flyMaxDist2D = 0.0;
        double importantMaxPos = 0.0, otherMaxPos = 0.0, flyMaxPos = 0.0;
        try {
            auto* cls = runtime.Class("Lens.Gameplay.Modules.Azur.AzurWorld");
            const Method* getAoi = cls
                ? runtime.TryMethod(cls, "get_AOI", "@ref", {}, true) : nullptr;
            Object* aoi = getAoi ? runtime.Invoke(getAoi) : nullptr;
            if (aoi != nullptr) {
                auto* aoiClass = runtime.Api().v1.il2cpp_object_get_class(aoi);
                const Method* getItems = runtime.TryMethod(
                    aoiClass, "GetCreateItemDict", "@ref", {});
                Object* dict = getItems ? runtime.Invoke(getItems, aoi) : nullptr;
                if (dict != nullptr) {
                    const auto items = runtime.Items(dict);
                    itemCount = static_cast<int>(items.size());
                    std::vector<double> distances;
                    distances.reserve(items.size());
                    const int importantType = runtime.Enum(
                        "Lens.Gameplay.Modules.Azur.EAOICheckType", "ImportantMonster");
                    const int otherType = runtime.Enum(
                        "Lens.Gameplay.Modules.Azur.EAOICheckType", "OtherMonster");
                    const int flyType = runtime.Enum(
                        "Lens.Gameplay.Modules.Azur.EAOICheckType", "FlyMonster");
                    for (Object* item : items) {
                        if (item == nullptr) continue;
                        auto* itemClass = runtime.Api().v1.il2cpp_object_get_class(item);
                        const Method* getPos = runtime.TryMethod(
                            itemClass, "GetPos", "UnityEngine.Vector3", {});
                        if (getPos == nullptr) continue;
                        auto* boxed = runtime.Invoke(getPos, item);
                        if (boxed == nullptr) continue;
                        const Vector3 position =
                            runtime.Value<Vector3>(boxed, "UnityEngine.Vector3");
                        if (!std::isfinite(position.x) || !std::isfinite(position.z)) continue;
                        const double dx = position.x - x;
                        const double dz = position.z - z;
                        distances.push_back(std::sqrt(dx * dx + dz * dz));
                        try {
                            const bool inRange = runtime.Read<bool>(
                                item, "m_IsInRange", "System.Boolean");
                            const float dist2D = runtime.Read<float>(
                                item, "m_Dist2D", "System.Single");
                            if (std::isfinite(dist2D)) {
                                itemAllMaxDist2D = std::max(itemAllMaxDist2D,
                                    static_cast<double>(dist2D));
                                if (inRange) {
                                    ++itemInRange;
                                    itemInRangeMaxDist2D = std::max(itemInRangeMaxDist2D,
                                        static_cast<double>(dist2D));
                                    try {
                                        const Method* getCheck =
                                            runtime.TryMethod(itemClass, "GetCheckType",
                                                "Lens.Gameplay.Modules.Azur.EAOICheckType", {});
                                        if (getCheck != nullptr) {
                                            auto* checkBox = runtime.Invoke(getCheck, item);
                                            if (checkBox != nullptr) {
                                                const int checkType = runtime.Value<std::int32_t>(
                                                    checkBox);
                                                const double posDistance =
                                                    std::sqrt(dx * dx + dz * dz);
                                                if (checkType == importantType) {
                                                    ++importantInRange;
                                                    importantMaxDist2D = std::max(
                                                        importantMaxDist2D,
                                                        static_cast<double>(dist2D));
                                                    importantMaxPos = std::max(
                                                        importantMaxPos, posDistance);
                                                } else if (checkType == otherType) {
                                                    ++otherInRange;
                                                    otherMaxDist2D = std::max(
                                                        otherMaxDist2D,
                                                        static_cast<double>(dist2D));
                                                    otherMaxPos = std::max(
                                                        otherMaxPos, posDistance);
                                                } else if (checkType == flyType) {
                                                    ++flyInRange;
                                                    flyMaxDist2D = std::max(
                                                        flyMaxDist2D,
                                                        static_cast<double>(dist2D));
                                                    flyMaxPos = std::max(
                                                        flyMaxPos, posDistance);
                                                }
                                            }
                                        }
                                    } catch (...) {}
                                }
                            }
                        } catch (...) {}
                    }
                    if (!distances.empty()) {
                        std::sort(distances.begin(), distances.end());
                        itemMaxXZ = distances.back();
                        itemP95XZ = distances[static_cast<std::size_t>(
                            (distances.size() - 1) * 95 / 100)];
                    }
                }
                const Method* getCheck = runtime.TryMethod(
                    aoiClass, "GetRangeCheckDict", "@ref", {});
                Object* checkDict = getCheck ? runtime.Invoke(getCheck, aoi) : nullptr;
                if (checkDict != nullptr)
                    rangeCheckCount = static_cast<int>(runtime.Items(checkDict).size());
            }
        } catch (...) {}
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range probe scale=" + std::to_string(scale) +
                " center=" + std::to_string(x) + "," + std::to_string(z) +
                " player=" + std::to_string(playerPosition.x) + "," +
                std::to_string(playerPosition.z) +
                " loadedMonsters=" + std::to_string(loaded) +
                " farthestLoadedXZ=" + std::to_string(static_cast<int>(std::lround(farthestLoaded))) +
                " groupMgrGroups=" + std::to_string(groups.size()) +
                " groupMgrUnits=" + std::to_string(units) +
                " groupMgrFarthestXZ=" + std::to_string(static_cast<int>(std::lround(farthestGroup))) +
                (groupsOk ? "" : " groupError=" + groupError));
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range item probe scale=" + std::to_string(scale) +
                " aiItems=" + std::to_string(itemCount) +
                " aiItemMaxXZ=" +
                    std::to_string(static_cast<int>(std::lround(itemMaxXZ))) +
                " aiItemP95XZ=" +
                    std::to_string(static_cast<int>(std::lround(itemP95XZ))) +
                " aiItemInRange=" + std::to_string(itemInRange) +
                " aiItemInRangeMaxDist2D=" +
                    std::to_string(static_cast<int>(std::lround(itemInRangeMaxDist2D))) +
                " aiItemAllMaxDist2D=" +
                    std::to_string(static_cast<int>(std::lround(itemAllMaxDist2D))) +
                " rangeCheckItems=" + std::to_string(rangeCheckCount));
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range type probe scale=" + std::to_string(scale) +
                " important=" + std::to_string(importantInRange) + "/" +
                std::to_string(static_cast<int>(std::lround(importantMaxDist2D))) + "/" +
                std::to_string(static_cast<int>(std::lround(importantMaxPos))) +
                " other=" + std::to_string(otherInRange) + "/" +
                std::to_string(static_cast<int>(std::lround(otherMaxDist2D))) + "/" +
                std::to_string(static_cast<int>(std::lround(otherMaxPos))) +
                " fly=" + std::to_string(flyInRange) + "/" +
                std::to_string(static_cast<int>(std::lround(flyMaxDist2D))) + "/" +
                std::to_string(static_cast<int>(std::lround(flyMaxPos))));
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range debug probe scale=" + std::to_string(scale) +
                " debugVisible=" + std::to_string(
                    AoiRuntimeInt(c, runtime, "GetWorldAOIDebugVisibleRange", "OtherMonster")) +
                " debugHeight=" + std::to_string(
                    AoiRuntimeInt(c, runtime, "GetWorldAOIDebugVisibleHeight", "OtherMonster")) +
                " desc=" + AoiDebugDesc(runtime, "OtherMonster"));
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("AOI range probe summary exception: ") + error.what());
    } catch (...) {}
}

bool SetAoiScaleRaw(Runtime& runtime, float scale) {
    try {
        auto* cls = runtime.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* set = cls
            ? runtime.TryMethod(cls, "set_AOIRangeScale", "System.Void",
                {"System.Single"}, true) : nullptr;
        if (set == nullptr) return false;
        float value = scale;
        runtime.Invoke(set, nullptr, {&value});
        return true;
    } catch (...) {
        return false;
    }
}

bool ReadAoiPlayerPos(Runtime& runtime, Vector3& position) {
    try {
        auto* cls = runtime.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* get = cls
            ? runtime.TryMethod(cls, "GetPlayerPos", "UnityEngine.Vector3", {}, true) : nullptr;
        if (get == nullptr) return false;
        auto* boxed = runtime.Invoke(get, nullptr);
        if (boxed == nullptr) return false;
        const Vector3 value = runtime.Value<Vector3>(boxed, "UnityEngine.Vector3");
        if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
            return false;
        if (std::fabs(value.x) < 0.01 && std::fabs(value.y) < 0.01 &&
            std::fabs(value.z) < 0.01)
            return false;
        position = value;
        return true;
    } catch (...) {
        return false;
    }
}

float ReadAoiScaleRaw(Runtime& runtime) {
    try {
        auto* cls = runtime.Class("Lens.Gameplay.Modules.Azur.WorldAOIMgr");
        const Method* get = cls
            ? runtime.TryMethod(cls, "get_AOIRangeScale", "System.Single", {}, true) : nullptr;
        if (get == nullptr) return 1.f;
        auto* boxed = runtime.Invoke(get, nullptr);
        return boxed ? runtime.Value<float>(boxed) : 1.f;
    } catch (...) {
        return 1.f;
    }
}

bool ChooseAoiProbeWildCenter(Context& c, Runtime& runtime, Vector3& center, int& scene) {
    try {
        WorldView view;
        std::string detail;
        if (!OpenWorld(runtime, view, detail)) return false;
        scene = CurrentScene(runtime, view);
        if (scene != 100 && scene != 101) return false;
        for (const auto& point : c.points) {
            if (point.scene != scene || point.kind != 'f') continue;
            const Category category = c.bossTable.Of(point.petId);
            if (category == Category::Protected || category == Category::Boss ||
                category == Category::Weekly)
                continue;
            center.x = static_cast<float>(point.x);
            center.y = static_cast<float>(point.y);
            center.z = static_cast<float>(point.z);
            return true;
        }
    } catch (...) {}
    return false;
}

void AoiRangeTrace(Context& c, Runtime& runtime, float scale) {
    const auto now = Clock::now();
    if (now < c.aoiRangeProbeTraceAt) return;
    c.aoiRangeProbeTraceAt = now + std::chrono::seconds(1);
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        now - c.aoiRangeProbePhaseStart).count();
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "AOI load trace scale=" + std::to_string(scale) +
            " elapsed=" + std::to_string(elapsed) +
            " " + AoiLoadedExtent(c, runtime, c.aoiRangeProbeCenter[0],
                c.aoiRangeProbeCenter[2]));
}

void TickAoiRangeProbe(Context& c, Runtime& runtime, Clock::time_point now) {
    if (c.aoiRangeProbePhase >= 3) return;
    if (c.running.load(std::memory_order_acquire)) {
        if (c.aoiRangeProbePhase == 1 || c.aoiRangeProbePhase == 2) {
            if (!c.aoiScaleApplied) SetAoiScaleRaw(runtime, c.aoiRangeProbeOriginalScale);
            c.aoiRangeProbePhase = 3;
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI range probe aborted because the loop started");
        }
        return;
    }
    Vector3 playerPosition{};
    if (!ReadAoiPlayerPos(runtime, playerPosition)) return;
    if (c.aoiRangeProbePhase == 1 || c.aoiRangeProbePhase == 2) {
        if (c.aoiRangeProbeFixedCenter && now >= c.aoiRangeProbeRefreshAt) {
            c.aoiRangeProbeRefreshAt = now + std::chrono::milliseconds(500);
            MoveAoi(c, runtime, c.aoiRangeProbeCenter[0], c.aoiRangeProbeCenter[1],
                c.aoiRangeProbeCenter[2]);
        }
    }
    if (c.aoiRangeProbePhase == 1)
        AoiRangeTrace(c, runtime, 1.f);
    else if (c.aoiRangeProbePhase == 2)
        AoiRangeTrace(c, runtime, 18.f);
    if (c.aoiRangeProbePhase == 1 || c.aoiRangeProbePhase == 2) {
        const double dx = playerPosition.x - c.aoiRangeProbeCenter[0];
        const double dz = playerPosition.z - c.aoiRangeProbeCenter[2];
        if (!c.aoiRangeProbeFixedCenter && dx * dx + dz * dz > 25.0) {
            c.aoiRangeProbeCenter[0] = playerPosition.x;
            c.aoiRangeProbeCenter[1] = playerPosition.y;
            c.aoiRangeProbeCenter[2] = playerPosition.z;
            SetAoiScaleRaw(runtime, c.aoiRangeProbePhase == 1 ? 1.f : 18.f);
            MoveAoi(c, runtime, playerPosition.x, playerPosition.y, playerPosition.z);
            if (now >= c.aoiRangeProbeMoveLogAt) {
                c.aoiRangeProbeMoveLogAt = now + std::chrono::seconds(5);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "AOI range probe player moved; keeping phase timer scale=" +
                        std::to_string(c.aoiRangeProbePhase == 1 ? 1.f : 18.f));
            }
        }
    }
    if (c.aoiRangeProbePhase == 0) {
        c.aoiRangeProbeOriginalScale = ReadAoiScaleRaw(runtime);
        Vector3 probeCenter = playerPosition;
        int probeScene = 0;
        const bool wildPointFound =
            ChooseAoiProbeWildCenter(c, runtime, probeCenter, probeScene);
        (void)wildPointFound;
        if (probeScene != 100 && probeScene != 101) {
            // Stay idle until the character enters a wild map; do not measure
            // the town/hub AOI and consume the one-shot probe there.
            c.aoiRangeProbePhase = 0;
            return;
        }
        // Measure around the actual controlled character. Moving the AOI
        // centre without the player made m_Dist2D measure player distance, not
        // the AOI radius.
        c.aoiRangeProbeFixedCenter = false;
        probeCenter = playerPosition;
        c.aoiRangeProbeCenter[0] = probeCenter.x;
        c.aoiRangeProbeCenter[1] = probeCenter.y;
        c.aoiRangeProbeCenter[2] = probeCenter.z;
        const auto snapshot = ReadPlayer(c.player);
        if (c.motion != nullptr && c.motion->acquire != nullptr && c.hold.id == 0 &&
            PlayerValid(snapshot) && !c.aoiRangeProbeFixedCenter) {
            CabbirdUnityPlayerMotionRequestV1 request{sizeof(request)};
            request.entity_id = snapshot.entity_id;
            request.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
            CabbirdGenerationHandleV1 handle{};
            if (Succeeded(c.motion->acquire(c.motion->user, &request, &handle))) {
                c.hold = handle;
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "AOI range probe holds player position");
            }
        }
        SetAoiScaleRaw(runtime, 1.f);
        MoveAoi(c, runtime, c.aoiRangeProbeCenter[0], c.aoiRangeProbeCenter[1],
            c.aoiRangeProbeCenter[2]);
        c.aoiRangeProbePhase = 1;
        c.aoiRangeProbeAt = now + std::chrono::seconds(20);
        c.aoiRangeProbePhaseStart = now;
        c.aoiRangeProbeTraceAt = now;
        c.aoiRangeProbeRefreshAt = now + std::chrono::milliseconds(500);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range probe start scale=1 originalScale=" +
                std::to_string(c.aoiRangeProbeOriginalScale) +
                " fixedWildCenter=" + std::to_string(c.aoiRangeProbeFixedCenter ? 1 : 0) +
                " scene=" + std::to_string(probeScene) +
                " center=" + std::to_string(c.aoiRangeProbeCenter[0]) + "," +
                std::to_string(c.aoiRangeProbeCenter[1]) + "," +
                std::to_string(c.aoiRangeProbeCenter[2]));
        return;
    }
    if (now < c.aoiRangeProbeAt) return;
    if (c.aoiRangeProbePhase == 1) {
        AoiRangeSummary(c, runtime, playerPosition, 1.f);
        SetAoiScaleRaw(runtime, 18.f);
        MoveAoi(c, runtime, c.aoiRangeProbeCenter[0], c.aoiRangeProbeCenter[1],
            c.aoiRangeProbeCenter[2]);
        c.aoiRangeProbePhase = 2;
        c.aoiRangeProbeAt = now + std::chrono::seconds(20);
        c.aoiRangeProbePhaseStart = now;
        c.aoiRangeProbeTraceAt = now;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "AOI range probe switch to scale=18");
        return;
    }
    if (c.aoiRangeProbePhase == 2) {
        AoiRangeSummary(c, runtime, playerPosition, 18.f);
        SetAoiScaleRaw(runtime, c.aoiRangeProbeOriginalScale);
        MoveAoi(c, runtime, playerPosition.x, playerPosition.y, playerPosition.z);
        ReleaseHold(c);
        c.aoiRangeProbePhase = 3;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI range probe done; scale restored to " +
                std::to_string(c.aoiRangeProbeOriginalScale));
    }
}

void TickSettle(Context& c, Runtime& runtime, const Settings& s,
                const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {

    if (now >= c.presenceLogAt) {
        c.presenceLogAt = now + std::chrono::seconds(1);
        std::string className = "none";
        if (const auto raw = c.lastClass.load(); raw != 0) {
            try {
                if (const char* name = runtime.Api().il2cpp_class_get_name(
                        reinterpret_cast<Class*>(raw)))
                    className = name;
            } catch (...) {}
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "presence diag calls=" + std::to_string(c.netSendCalls.load()) +
                " stateUpdates=" + std::to_string(c.stateUpdatePackets.load()) +
                " rewrites=" + std::to_string(c.presenceRewrites.load()) +
                " targetValid=" + std::to_string(c.presenceTargetValid.load() ? 1 : 0) +
                " scanActive=" + std::to_string(c.presenceScanActive ? 1 : 0) +
                " count=" + std::to_string(c.diagCount.load()) +
                " owner=" + std::to_string(c.diagOwner.load()) +
                " uuid=" + std::to_string(c.diagUuid.load()) +
                " match=" + std::to_string(c.diagMatch.load()) +
                " pos=" + std::to_string(c.diagPos.load()) +
                " class=" + className +
                " msgId=" + std::to_string(c.diagMsgId.load()) +
                " bytes=" + std::to_string(c.diagBytes.load()) +
                " proto=" + std::to_string(c.diagProto.load()));
    }
    MaintainPresenceScan(c, runtime, now);
    if (now < c.settleAt) return;
    if (BossRouteCategory(c)) {
        RefreshStoryState(c, runtime, now);
        if (c.storyPlaying) {
            c.settleDeadline = now + std::chrono::seconds(30);
            return;
        }
    }
    HoldPresence(c, runtime, now);
    if (now >= c.advanceAt && c.advanceNow.exchange(false)) {
        Access advanceAccess(runtime, c.bossTable);
        bool remaining = false;
        for (const auto& info : advanceAccess.Monsters()) {
            if (!TargetWanted(c, advanceAccess, info, s)) continue;
            if (c.killedIds.count(info.id) != 0) continue;
            if (info.uuid != 0 && c.killedUuids.count(info.uuid) != 0) continue;
            remaining = true;
            break;
        }
        if (!remaining) {
            NextVisit(c, runtime, s, player, now);
            return;
        }
    }
    if (c.aoiTargetValid && now >= c.aoiRefreshAt) {
        MoveAoi(c, runtime, c.aoiTarget.x, c.aoiTarget.y, c.aoiTarget.z);
        c.aoiRefreshAt = now + std::chrono::milliseconds(500);
    }
    Access access(runtime, c.bossTable);
    const auto infos = access.Monsters();
    if (!c.stateLogged && !infos.empty()) {
        c.stateLogged = true;
        std::string aliveEnum = "?";
        try { aliveEnum = std::to_string(runtime.Enum(kAliveState, "Alive")); } catch (...) {}
        std::string sample;
        for (const auto& info : infos) {
            if (!sample.empty()) sample += ' ';
            sample += std::to_string(info.petId) + "=" + std::to_string(info.aliveState);
            if (sample.size() > 200) break;
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "aliveState Alive=" + aliveEnum + " sample " + sample);
    }
    int targets{};
    for (const auto& info : infos) if (TargetWanted(c, access, info, s)) ++targets;
    c.lastEntities = static_cast<int>(infos.size());
    c.lastTargets = targets;
    if (c.visitAoi && now >= c.aoiProgressAt) {
        c.aoiProgressAt = now + std::chrono::seconds(3);
        const double progressX = c.route.empty() ? 0.0 : c.route[c.cursor].x;
        const double progressZ = c.route.empty() ? 0.0 : c.route[c.cursor].z;
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - c.aoiVisitStart).count();
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI settle progress center=" + std::to_string(progressX) + "," +
                std::to_string(progressZ) + " elapsedMs=" + std::to_string(elapsedMs) +
                " entities=" + std::to_string(infos.size()) +
                " targets=" + std::to_string(targets) +
                " rewrites=" + std::to_string(c.presenceRewrites.load()));
    }
    const double routeX = c.route.empty() ? player.position[0] : c.route[c.cursor].x;
    const double routeY = c.route.empty() ? player.position[1] : c.route[c.cursor].y;
    const double routeZ = c.route.empty() ? player.position[2] : c.route[c.cursor].z;
    const bool bossCategory = c.visitBoss && BossRouteCategory(c);
    if (bossCategory && targets > 0 && c.storyHookActive.load(std::memory_order_acquire)) {
        const int attempted = c.storySuppressAttemptedId.load(std::memory_order_acquire);
        if (attempted == 0 && !c.storySuppressArmed.load(std::memory_order_acquire)) {
            c.storySuppressArmed.store(true, std::memory_order_release);
            const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count();
            c.storySuppressUntilMs.store(nowMs + 15000, std::memory_order_release);
            c.storySuppressAttemptedId.store(-1, std::memory_order_release);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss story suppress armed");
        }
    }
    if (c.visitBoss && targets > 0 && !c.bossTargetLogged) {
        const EntityInfo* nearest = nullptr;
        double nearestDistance = 1e18;
        for (const auto& info : infos) {
            if (!TargetWanted(c, access, info, s)) continue;
            const double dx = info.x - routeX;
            const double dy = info.y - routeY;
            const double dz = info.z - routeZ;
            const double distance = dx * dx + dy * dy + dz * dz;
            if (distance < nearestDistance) {
                nearestDistance = distance;
                nearest = &info;
            }
        }
        if (nearest != nullptr) {
            c.bossTargetLogged = true;
            const double px = nearest->x - player.position[0];
            const double py = nearest->y - player.position[1];
            const double pz = nearest->z - player.position[2];
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss target found routePet=" +
                    std::to_string(c.route.empty() ? 0 : c.route[c.cursor].petId) +
                    " pet=" + std::to_string(nearest->petId) +
                    " routeDist=" + std::to_string(std::sqrt(nearestDistance)) +
                    " playerDist=" +
                    std::to_string(std::sqrt(px * px + py * py + pz * pz)) +
                    " pos=" + std::to_string(nearest->x) + "," +
                    std::to_string(nearest->y) + "," + std::to_string(nearest->z));
        }
    }
    if (bossCategory && !c.interactTried && now >= c.bossFieldProbeAt) {
        c.bossFieldProbeAt = now + std::chrono::seconds(1);
        if (TryBossFieldInteractAt(c, runtime, routeX, routeZ, true)) {
            c.interactTried = true;
            return;
        }
        const EntityInfo* nearest = nullptr;
        double nearestDistance = 1e18;
        for (const auto& info : infos) {
            if (!TargetWanted(c, access, info, s)) continue;
            const double dx = info.x - routeX;
            const double dz = info.z - routeZ;
            const double distance = dx * dx + dz * dz;
            if (distance < nearestDistance) {
                nearestDistance = distance;
                nearest = &info;
            }
        }
        if (nearest != nullptr && nearestDistance > 2.0 * 2.0) {
            if (TryBossFieldInteractAt(c, runtime, nearest->x, nearest->z, true)) {
                c.interactTried = true;
                return;
            }
        }
    }
    if (c.visitBoss && !c.bossRefined && targets > 0 && !SkipBossRefine(c)) {
        const EntityInfo* nearest = nullptr;
        double nearestDistance = 1e18;
        for (const auto& info : infos) {
            if (!TargetWanted(c, access, info, s)) continue;
            const double dx = info.x - routeX;
            const double dy = info.y - routeY;
            const double dz = info.z - routeZ;
            const double distance = dx * dx + dy * dy + dz * dz;
            if (distance < nearestDistance) {
                nearestDistance = distance;
                nearest = &info;
            }
        }
        const int routePet = c.route.empty() ? 0 : c.route[c.cursor].petId;
        if (nearest != nullptr && nearestDistance > 3.5 * 3.5 &&
            (nearestDistance < 40.0 * 40.0 ||
             (routePet > 0 && nearest->petId == routePet))) {
            Visit exact;
            exact.scene = c.routeScene;
            exact.x = nearest->x;
            exact.y = nearest->y;
            exact.z = nearest->z;
            exact.groups = 1;
            exact.stage = Stage::Route;
            exact.boss = true;
            c.bossRefined = true;
            StartTravel(c, exact, player, now);
            if (c.travel.active) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss refine teleport to " + std::to_string(exact.x) + "," +
                        std::to_string(exact.y) + "," + std::to_string(exact.z));
                c.phase = Phase::Travel;
                return;
            }
        }
    }
    if (c.visitBoss && !bossCategory && targets > 0 && !c.interactTried && !c.route.empty()) {
        c.interactTried = true;
        TryBossInteractAt(c, runtime, c.route[c.cursor].x, c.route[c.cursor].z);
    }
    if (c.visitAoi && targets > 0 && !c.aoiTargetLogged) {
        c.aoiTargetLogged = true;
        c.visitTargetPeak = std::max(c.visitTargetPeak, targets);
        const double ax = c.route.empty() ? 0.0 : c.route[c.cursor].x;
        const double az = c.route.empty() ? 0.0 : c.route[c.cursor].z;
        const bool routeBoss = !c.route.empty() && c.route[c.cursor].boss;
        const int routePet = c.route.empty() ? 0 : c.route[c.cursor].petId;
        const double centerDx = player.position[0] - ax;
        const double centerDz = player.position[2] - az;
        const double centerDistance = std::sqrt(centerDx * centerDx + centerDz * centerDz);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "AOI target appeared routeBoss=" + std::to_string(routeBoss ? 1 : 0) +
                " pet=" + std::to_string(routePet) +
                " center=" + std::to_string(ax) + "," + std::to_string(az) +
                " targets=" + std::to_string(targets) + " " +
                AoiNearbySummary(c, runtime, ax, az) + " " +
                AoiLoadedExtent(c, runtime, ax, az) +
                " player=" + std::to_string(player.position[0]) + "," +
                std::to_string(player.position[2]) +
                " centerDist=" + std::to_string(centerDistance));
    }
    if (targets > 0 && now >= c.aoiLoadUntil) {
        c.phase = Phase::Kill;
        c.nextKill = now;
        c.killRounds = 0;
        c.emptyRounds = 0;
        return;
    }
    if (now >= c.settleDeadline) {
        if (c.visitAoi) {
            const double ax = c.route.empty() ? 0.0 : c.route[c.cursor].x;
            const double az = c.route.empty() ? 0.0 : c.route[c.cursor].z;
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "AOI settle timeout center=" + std::to_string(ax) + "," +
                    std::to_string(az) + " " +
                    AoiNearbySummary(c, runtime, ax, az) + " " +
                    AoiLoadedExtent(c, runtime, ax, az));
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "settle timeout at scene " + std::to_string(c.routeScene) + " entities=" +
                std::to_string(c.lastEntities) + " targets=" + std::to_string(c.lastTargets) +
                " nearby=" + NearbySummary(c, runtime, player));
        if (c.visitBoss) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss encounter did not start at scene " + std::to_string(c.routeScene) +
                    " position " + std::to_string(c.route.empty() ? 0.0 : c.route[c.cursor].x) + "," +
                    std::to_string(c.route.empty() ? 0.0 : c.route[c.cursor].z) +
                    " nearby=" + NearbySummary(c, runtime, player));
        }
        NextVisit(c, runtime, s, player, now);
    }
}

// EntityManager.IsEntityDead is the same check the exploration tools use to
// confirm a kill; it is server-driven and can lag. The entity's own aliveState
// is the client-side truth and updates on the death frame, so it is read first.
int AliveStateOf(Runtime& r, std::int32_t id) {
    try {
        const Method* get = r.TryMethod(kManager, "GetEntity", kHandle, {"System.Int32"}, true);
        if (get == nullptr) return -1;
        auto value = id;
        Object* handle = r.Invoke(get, nullptr, {&value});
        if (handle == nullptr) return -1;
        auto* handleClass = r.Api().v1.il2cpp_object_get_class(handle);
        const Method* valid = r.TryMethod(handleClass, "IsValid", "System.Boolean");
        if (valid == nullptr || !r.Value<bool>(r.Invoke(valid, handle))) return -1;
        const Method* entity = r.TryMethod(handleClass, "get_entity", "@ref");
        if (entity == nullptr) return -1;
        Object* entityObject = r.Invoke(entity, handle);
        if (entityObject == nullptr) return -1;
        Object* data = r.Ref(entityObject, "data", "@ref");
        if (data == nullptr) return -1;
        const Method* state = r.TryMethod(r.Api().v1.il2cpp_object_get_class(data),
            "get_aliveState", kAliveState);
        if (state == nullptr) return -1;
        auto* boxed = r.Invoke(state, data);
        return boxed ? r.Value<std::int32_t>(boxed, kAliveState) : -1;
    } catch (...) {
        return -1;
    }
}

// Server-side death flag; lags the client aliveState but is authoritative once
// it flips. Used only when the entity handle is already gone.
bool EntityDead(Runtime& r, std::int32_t id) {
    try {
        const Method* method = r.TryMethod(kManager, "IsEntityDead", "System.Boolean",
            {"System.Int32"}, true);
        if (method == nullptr) return false;
        auto value = id;
        auto* boxed = r.Invoke(method, nullptr, {&value});
        return boxed != nullptr && r.Value<bool>(boxed);
    } catch (...) {
        return false;
    }
}

bool TryInstantKill(Runtime& r, std::int32_t id) {
    try {
        const Method* get = r.TryMethod(kManager, "GetEntity", kHandle, {"System.Int32"}, true);
        if (get == nullptr) return false;
        auto value = id;
        Object* handle = r.Invoke(get, nullptr, {&value});
        if (handle == nullptr) return false;
        const Method* kill = r.TryMethod("Lens.Gameplay.Modules.BigWorld.EntityUtility",
            "KillAliveEntity", "System.Void",
            {"Lens.Gameplay.Modules.BigWorld.EntityHandle", "System.Int32"}, true);
        if (kill == nullptr) return false;
        int damage = 0;
        r.Invoke(kill, nullptr, {&handle, &damage});
        return true;
    } catch (...) {
        return false;
    }
}

// Count the entities this spot has struck whose own aliveState left the value
// it had when the first hit landed. The baseline is read from the entity, so
// no assumption is made about which enum value means "alive".
void SettleStruck(Context& c, Runtime& runtime, Clock::time_point now) {
    // When the game's death event is hooked, that event is the only counter;
    // the aliveState fallback would double count.
    if (c.deathHookActive.load(std::memory_order_acquire)) return;
    const auto classify = [&](std::int32_t petId) {
        if (std::find(kButterflyPets.begin(), kButterflyPets.end(), petId) != kButterflyPets.end())
            c.butterflyKills.fetch_add(1, std::memory_order_relaxed);
        else if (std::find(kBatPets.begin(), kBatPets.end(), petId) != kBatPets.end())
            c.batKills.fetch_add(1, std::memory_order_relaxed);
        else
            c.otherKills.fetch_add(1, std::memory_order_relaxed);
    };
    for (auto it = c.struck.begin(); it != c.struck.end();) {
        const int state = AliveStateOf(runtime, it->first);
        if (state < 0) {
            // The handle is gone. Only a positive server death flag counts it;
            // an entity that merely left the loaded area does not.
            if (EntityDead(runtime, it->first)) {
                c.kills.fetch_add(1, std::memory_order_relaxed);
                classify(it->second.petId);
                if (!c.passKilled) {
                    c.passStarted = now;
                    c.passKilled = true;
                }
                c.lastKillAt = now;
                if (it->second.uuid != 0) c.killedUuids.insert(it->second.uuid);
                else c.killedIds.insert(it->first);
            }
            it = c.struck.erase(it);
        } else if (state != it->second.state) {
            c.kills.fetch_add(1, std::memory_order_relaxed);
            classify(it->second.petId);
            if (!c.passKilled) {
                c.passStarted = now;
                c.passKilled = true;
            }
            c.lastKillAt = now;
            if (it->second.uuid != 0) c.killedUuids.insert(it->second.uuid);
            else c.killedIds.insert(it->first);
            it = c.struck.erase(it);
        } else {
            ++it;
        }
    }
}

void TickKill(Context& c, Runtime& runtime, const CabbirdIl2CppApiV2& api, const Settings& s,
              const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    HoldPresence(c, runtime, now);
    MaintainPresenceScan(c, runtime, now);
    if (BossRouteCategory(c)) {
        RefreshStoryState(c, runtime, now);
        if (c.storyPlaying) {
            c.settleDeadline = now + std::chrono::seconds(30);
            return;
        }
    }
    if (now >= c.advanceAt && c.advanceNow.exchange(false)) {
        NextVisit(c, runtime, s, player, now);
        return;
    }
    if (now < c.nextKill) return;
    const bool legacyOrdinary = kLegacyOrdinarySweep && c.stageOrdinary && !c.visitBoss;
    double interval = s.killInterval;
    if (!legacyOrdinary)
        interval *= 0.7 + static_cast<double>(std::random_device{}() % 60) / 100.0;
    c.nextKill = now + std::chrono::milliseconds(static_cast<int>(interval * 1000.0));
    SettleStruck(c, runtime, now);
    Access access(runtime, c.bossTable);
    const auto infos = access.Monsters();
    if (c.visitAoi) {
        double maxDist = 0.0;
        for (const auto& info : infos) {
            const double dx = info.x - c.aoiTarget.x;
            const double dz = info.z - c.aoiTarget.z;
            maxDist = std::max(maxDist, std::sqrt(dx * dx + dz * dz));
        }
        c.aoiVisitFarthest = std::max(c.aoiVisitFarthest, maxDist);
    }
    struct Target {
        double distance{};
        std::int32_t id{};
        std::uint64_t uuid{};
        std::int32_t state{};
        std::int32_t petId{};
        int hits{};
    };
    std::vector<Target> targets;
    targets.reserve(infos.size());
    // Wanted entities that are still inside their rarity watch window. They
    // keep the current spot alive; otherwise an all-young spot would be left
    // after two empty passes and the wait would never finish.
    int settleHeld = 0;
    Clock::time_point heldReady{};
    const auto settleMs = static_cast<long long>(std::llround(s.raritySettle * 1000.0f));
    for (const auto& info : infos) {
        // Observe every entity first, wanted or not: the settle clock and the
        // late-flag detector are what distinguish "no special spawned" from
        // "a special was hit before its roll arrived".
        {
            auto& seenAt = c.firstSeen[info.id];
            if (seenAt == Clock::time_point{}) seenAt = now;
            const auto known = c.seenVariant.find(info.id);
            if (known == c.seenVariant.end()) {
                c.seenVariant[info.id] = info.variant;
            } else if (!known->second && info.variant) {
                known->second = true;
                if (c.lateFlipLogs < 8) {
                    ++c.lateFlipLogs;
                    const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - seenAt).count();
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        "rarity late-flip pet=" + std::to_string(info.petId) +
                            " id=" + std::to_string(info.id) +
                            " ageMs=" + std::to_string(ageMs) +
                            " s=" + std::to_string(info.special) +
                            " sp=" + std::to_string(info.specialParam) +
                            " c=" + std::to_string(info.colorful) +
                            " f=" + std::to_string(info.flash ? 1 : 0));
                }
            }
            c.sweepSeen.insert(info.id);
            if (info.variant) c.sweepVariants.insert(info.id);
        }
        if (!TargetWanted(c, access, info, s)) {
            // Record why the entity was not a damage target; this is what tells
            // a protection skip apart from a species/switch skip.
            if (info.variant) {
                c.filterVariant.fetch_add(1, std::memory_order_relaxed);
                c.variantSkippedIds.insert(info.id);
            }
            else if (info.category == Category::Protected)
                c.filterProtected.fetch_add(1, std::memory_order_relaxed);
            else if (!info.rarityReadable)
                c.filterUnreadable.fetch_add(1, std::memory_order_relaxed);
            else c.filterSwitch.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // A dead entity can stay in the monster list for a few frames; never
        // strike or count the same identity twice.
        if (c.killedIds.count(info.id) != 0) continue;
        if (info.uuid != 0 && c.killedUuids.count(info.uuid) != 0) continue;
        {
            const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - c.firstSeen[info.id]).count();
            if (ageMs < settleMs) {
                ++c.settleSkipped;
                ++settleHeld;
                const auto ready = c.firstSeen[info.id] + std::chrono::milliseconds(settleMs);
                if (ready > heldReady) heldReady = ready;
                continue;
            }
        }
        const double dx = player.position[0] - info.x;
        const double dy = player.position[1] - info.y;
        const double dz = player.position[2] - info.z;
        double squared = dx * dx + dy * dy + dz * dz;
        if (c.visitBoss && !c.route.empty()) {
            const double bx = c.route[c.cursor].x - info.x;
            const double by = c.route[c.cursor].y - info.y;
            const double bz = c.route[c.cursor].z - info.z;
            squared = bx * bx + by * by + bz * bz;
        }
        if (c.visitBoss && squared > 40.0 * 40.0) {
            const int routePet = c.route.empty() ? 0 : c.route[c.cursor].petId;
            if (routePet <= 0 || info.petId != routePet) continue;
        }
        const auto struck = c.struck.find(info.id);
        const int hits = struck != c.struck.end() ? struck->second.hits : 0;
        targets.push_back(Target{squared, info.id, info.uuid, info.aliveState, info.petId, hits});
    }
    // Drop settle bookkeeping for entities that are no longer loaded, so a long
    // sweep does not accumulate ids.
    if (c.firstSeen.size() > infos.size()) {
        std::set<std::int32_t> live;
        for (const auto& info : infos) live.insert(info.id);
        for (auto it = c.firstSeen.begin(); it != c.firstSeen.end();) {
            if (live.count(it->first) == 0) {
                c.seenVariant.erase(it->first);
                it = c.firstSeen.erase(it);
            } else {
                ++it;
            }
        }
    }
    c.lastEntities = static_cast<int>(infos.size());
    c.lastTargets = static_cast<int>(targets.size());
    c.visitTargetPeak = std::max(c.visitTargetPeak, static_cast<int>(targets.size()));
    if (c.visitBoss && !targets.empty() && now >= c.bossRefineAt && !SkipBossRefine(c)) {
        const EntityInfo* nearest = nullptr;
        double nearestPlayer = 1e18;
        for (const auto& info : infos) {
            if (!TargetWanted(c, access, info, s)) continue;
            const double dx = info.x - player.position[0];
            const double dy = info.y - player.position[1];
            const double dz = info.z - player.position[2];
            const double distance = dx * dx + dy * dy + dz * dz;
            if (distance < nearestPlayer) {
                nearestPlayer = distance;
                nearest = &info;
            }
        }
        if (nearest != nullptr && nearestPlayer > 4.0 * 4.0) {
            Visit exact;
            exact.scene = c.routeScene;
            exact.x = nearest->x;
            exact.y = nearest->y;
            exact.z = nearest->z;
            exact.groups = 1;
            exact.stage = Stage::Route;
            exact.boss = true;
            exact.petId = c.route[c.cursor].petId;
            c.bossRefineAt = now + std::chrono::seconds(1);
            StartTravel(c, exact, player, now);
            if (c.travel.active) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "boss refine teleport to " + std::to_string(exact.x) + "," +
                        std::to_string(exact.y) + "," + std::to_string(exact.z));
                c.phase = Phase::Travel;
                return;
            }
        }
    }
    if (targets.empty()) {
        if (c.visitBoss) {
            if (now >= c.settleDeadline)
                NextVisit(c, runtime, s, player, now);
            return;
        }
        // Stay while wanted entities wait out their rarity window. The cap
        // keeps a continuously streaming spot from holding forever.
        if (settleHeld > 0 && now < heldReady &&
            now < c.aoiVisitStart + std::chrono::seconds(20))
            return;
        if (++c.emptyRounds >= 2) {
            if (c.kills.load(std::memory_order_relaxed) == c.visitKillsStart && c.lastEntities > 0) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    "entities present but none wanted at scene " + std::to_string(c.routeScene) +
                        " nearby=" + NearbySummary(c, runtime, player));
            }
            NextVisit(c, runtime, s, player, now);
        }
        return;
    }
    // 0.4.9 ordinary fallback: nearest 16 targets per round. The 0.40.x path
    // below keeps the later full-target submission (no 4-7/8-12 truncation).
    if (legacyOrdinary) {
        std::sort(targets.begin(), targets.end(),
            [](const Target& a, const Target& b) { return a.distance < b.distance; });
        constexpr std::size_t kLegacyChunk = 16;
        if (targets.size() > kLegacyChunk) targets.resize(kLegacyChunk);
    }
    // For the 0.40.x path there is no target-count selection: every legal
    // target currently in the AOI is submitted to the damage pipeline.
    std::vector<std::int32_t> ids;
    ids.reserve(targets.size());
    for (const auto& target : targets) {
        ids.push_back(target.id);
        auto& entry = c.struck[target.id];
        if (entry.uuid != target.uuid) {
            entry = StruckEntity{target.uuid, target.state, target.petId,
                c.bossTable.Of(target.petId) != Category::Ordinary, 0};
        }
        ++entry.hits;
    }
    std::uint32_t hits = static_cast<std::uint32_t>(s.maxHits);
    if (!legacyOrdinary) {
        const std::uint32_t low = std::min<std::uint32_t>(8, hits);
        hits = low + std::random_device{}() % (hits - low + 1);
    }
    const auto killsBeforeStrike = c.kills.load(std::memory_order_relaxed);
    const auto result = c.aura.Strike(api, ids, hits);
    if (!result.error.empty()) ReportError(c, result.error);
    SettleStruck(c, runtime, now);
    ++c.killRounds;
    const auto killsAfterStrike = c.kills.load(std::memory_order_relaxed);
    if (killsAfterStrike == killsBeforeStrike) ++c.killNoProgressRounds;
    else c.killNoProgressRounds = 0;
    if (legacyOrdinary) {
        // 0.4.9 used an absolute 40-round cap instead of the later
        // zero-progress guard. Keep that cap for the fallback ordinary path.
        if (c.killRounds >= 40) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "legacy ordinary kill round cap scene=" + std::to_string(c.routeScene) +
                    " rounds=" + std::to_string(c.killRounds) +
                    " remainingTargets=" + std::to_string(c.lastTargets));
            NextVisit(c, runtime, s, player, now);
            return;
        }
    } else if (c.killNoProgressRounds >= 20) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "kill stalled with zero progress scene=" + std::to_string(c.routeScene) +
                " rounds=" + std::to_string(c.killRounds) +
                " peakTargets=" + std::to_string(c.visitTargetPeak) +
                " remainingTargets=" + std::to_string(c.lastTargets));
        NextVisit(c, runtime, s, player, now);
        return;
    }
    if (c.visitBoss && c.killRounds >= 160) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "boss kill round cap scene=" + std::to_string(c.routeScene) +
                " rounds=" + std::to_string(c.killRounds) +
                " remainingTargets=" + std::to_string(c.lastTargets));
        if (c.visitBoss && c.kills.load(std::memory_order_relaxed) == c.visitKillsStart) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                "boss at " + std::to_string(c.route.empty() ? 0.0 : c.route[c.cursor].x) + "," +
                    std::to_string(c.route.empty() ? 0.0 : c.route[c.cursor].z) +
                    " took no damage; the encounter may need a manual start");
        }
        NextVisit(c, runtime, s, player, now);
    }
}

void TickSwitch(Context& c, Runtime& runtime, Clock::time_point now) {
    WorldView view;
    std::string detail;
    if (!OpenWorld(runtime, view, detail)) {
        if (now >= c.switching.deadline) {
            c.switching.active = false;
            const int index = SceneIndex(c.switching.target);
            if (index >= 0) c.done[index] = true;
            c.phase = Phase::Wait;
            c.waitUntil = now + std::chrono::seconds(120);
            ReportError(c, "the map could not be read while switching");
        }
        return;
    }
    const int scene = CurrentScene(runtime, view);
    if (scene == c.switching.target) {
        if (ScenePrepared(runtime, view)) {
            c.switching.active = false;
            c.phase = Phase::Scan;
            return;
        }
        if (now >= c.switching.deadline) {
            c.switching.active = false;
            const int index = SceneIndex(c.switching.target);
            if (index >= 0) c.done[index] = true;
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                "map " + std::to_string(c.switching.target) + " did not finish loading");
            c.phase = Phase::Scan;
        }
        return;
    }
    if (!c.switching.requested) {
        c.switching.requested = true;
        if (!RequestSceneTransfer(runtime, c.switching.target)) {
            c.switching.active = false;
            const int index = SceneIndex(c.switching.target);
            if (index >= 0) c.done[index] = true;
            ReportError(c, "world transfer request was rejected");
            c.phase = Phase::Wait;
            c.waitUntil = now + std::chrono::seconds(120);
            return;
        }
    }
    if (now >= c.switching.deadline) {
        c.switching.active = false;
        const int index = SceneIndex(c.switching.target);
        if (index >= 0) c.done[index] = true;
        ReportError(c, "world transfer timed out");
        c.phase = Phase::Wait;
        c.waitUntil = now + std::chrono::seconds(120);
    }
}

bool HasAny(std::string_view text, std::initializer_list<const char*> keys) {
    for (const auto* key : keys)
        if (text.find(key) != std::string_view::npos) return true;
    return false;
}

// One-shot IL2CPP probe: dump the methods of the entity/death chain and every
// class whose name mentions death, so the exact death callback can be found
// instead of guessing from aliveState.
void ProbeApi(Context& c, Runtime& r) {
    const auto& api = r.Api();
    const auto& v = api.v1;
    int lines = 0;
    const int limit = 3000;
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "PROBE begin");
    const auto dumpMethods = [&](Class* cls, const std::string& label, bool filter) {
        if (cls == nullptr || lines >= limit) return;
        void* iterator{};
        while (const auto* method = v.il2cpp_class_get_methods(cls, &iterator)) {
            if (lines >= limit) return;
            const char* name = v.il2cpp_method_get_name(method);
            if (name == nullptr) continue;
            if (filter && !HasAny(name, {"Dead", "Death", "Die", "Kill", "Alive", "add_", "remove_"}))
                continue;
            std::string signature;
            const auto params = v.il2cpp_method_get_param_count(method);
            for (std::uint32_t i = 0; i < params; ++i) {
                if (i != 0) signature += ',';
                signature += r.TypeName(v.il2cpp_method_get_param(method, i));
            }
            std::uint32_t implementation{};
            const bool isStatic = (v.il2cpp_method_get_flags(method, &implementation) & 0x10U) != 0;
            const auto* returns = v.il2cpp_method_get_return_type(method);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "PROBE " + label + " " + name + "(" + signature + ") -> " +
                    (returns ? r.TypeName(returns) : "?") + (isStatic ? " static" : ""));
            ++lines;
        }
    };
    const auto dumpFields = [&](Class* cls, const std::string& label) {
        if (cls == nullptr) return;
        for (const char* name : {"m_onDead", "onDead", "OnDead", "m_onDeath", "onDeath", "OnDeath",
                 "deadEvent", "m_deadEvent", "m_deadAction", "OnDeadEvent", "m_onKill", "onKill"}) {
            auto* field = v.il2cpp_class_get_field_from_name(cls, name);
            if (field == nullptr) continue;
            auto* type = v.il2cpp_field_get_type(field);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "PROBE " + label + " field " + name + " : " + (type ? r.TypeName(type) : "?"));
        }
    };
    try {
        const char* known[] = {
            "Lens.Gameplay.Modules.BigWorld.EntityManager",
            "Lens.Gameplay.Modules.BigWorld.Entity",
            "Lens.Gameplay.Modules.BigWorld.EntityHandle",
            "Lens.Gameplay.Modules.BigWorld.BaseData",
            "Lens.Gameplay.Modules.BigWorld.MonsterData",
            "Lens.Gameplay.Modules.BigWorld.AliveData",
            "Lens.Gameplay.Modules.BigWorld.AliveProperty",
            "Lens.Gameplay.Modules.BigWorld.DamageElement",
            "Lens.Gameplay.Modules.Azur.EnemyUnit",
            "Lens.Gameplay.Modules.Azur.WorldAOIMgr",
            "Azur.Gameplay.World.Service.Map.MapService",
            "Azur.Gameplay.World.Service.Map.LocalMap",
            "Azur.Gameplay.World.Service.Map.ServerMap",
            "Lens.Gameplay.Modules.BigWorld.ExternalManager",
            "Lens.Gameplay.Modules.BigWorld.PreloadMonsterComponent",
            "Lens.Gameplay.Modules.BigWorld.EntityManager.CreateMonsterData",
            "Lens.Gameplay.Modules.BigWorld.AffixBossEntity",
            "Lens.Gameplay.Modules.BigWorld.WeeklyBossEntity",
            "Lens.Gameplay.Modules.BigWorld.BossEntity",
            "Azur.Gameplay.World.BossManager",
            "Azur.Gameplay.MapManager.MapManager",
            "Lens.Gameplay.UI.MapStore",
            "Protocal.Cs.WorldSpecialMonster",
            "Lens.Gameplay.UI.MapNodeBase",
            "Azur.Gameplay.Units.World.WorldInstanceCreationData",
            "Azur.Gameplay.Table.WorldMapTable",
            "Azur.Gameplay.Table.WorldMapObjCfgData",
        };
        for (const char* name : known) {
            try {
                auto* cls = r.Class(name);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "PROBE known class " + std::string(name));
                dumpMethods(cls, std::string("known ") + name, false);
                dumpFields(cls, std::string("known ") + name);
            } catch (...) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "PROBE known class missing " + std::string(name));
            }
        }
        auto* domain = v.il2cpp_domain_get();
        std::size_t assemblyCount{};
        const auto** assemblies = domain ? v.il2cpp_domain_get_assemblies(domain, &assemblyCount) : nullptr;
        if (assemblies != nullptr && assemblyCount <= 4096) {
            for (std::size_t i = 0; i < assemblyCount && lines < limit; ++i) {
                auto* image = v.il2cpp_assembly_get_image(assemblies[i]);
                const char* imageName = image ? v.il2cpp_image_get_name(image) : nullptr;
                if (imageName == nullptr || std::string_view(imageName) != "Assembly-CSharp.dll") continue;
                const auto classCount = api.il2cpp_image_get_class_count(image);
                for (std::size_t j = 0; j < classCount && lines < limit; ++j) {
                    auto* cls = api.il2cpp_image_get_class(image, j);
                    if (cls == nullptr) continue;
                    const char* className = api.il2cpp_class_get_name(cls);
                    const char* namespaze = api.il2cpp_class_get_namespace(cls);
                    const std::string full = std::string(namespaze ? namespaze : "") + "." +
                        (className ? className : "");
                    if (!HasAny(full, {"Dead", "Death", "Kill", "Alive", "Monster", "Entity", "Damage", "AOI", "Boss", "WorldMap"}))
                        continue;
                    dumpMethods(cls, "scan " + full, true);
                }
            }
        }
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "PROBE aborted by an exception");
    }
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "PROBE end lines=" + std::to_string(lines));
}

constexpr const char* kDumpFilters[] = {
    "WorldMapObjCfgData",
    "BossField",
    "BossArea",
    "MapMark",
    // 0.20.0 boss trigger research: battle state, story/CG, area triggers,
    // world interact kinds and the Kibo boss classes.
    "ManagedBattle",
    "Battle",
    "Story",
    "AreaTrigger",
    "InteractType",
    "KiBoBoss",
    "MonsterCreateState",
    "MediaPack",
    "WorldSpawner",
    "PageStory",
    "TDWorldInteract",
    // 0.27.1 probe: whole-map server view, MapStore list, and map node lists.
    "MapManager",
    "MapStore",
    "WorldSpecialMonster",
    "MapNodeBase",
    // 0.32.5 AOI camera/window research: the created AOI items carry the
    // actual streaming window positions. Dump the item base and AABB struct.
    "AOIItemBase",
    "AABB2D",
};

void TickFieldDumps(Context& c) {
    if (c.dump == nullptr || c.dump->run == nullptr || c.dump->state == nullptr ||
        c.directory.empty() || c.dumpIndex < 0)
        return;
    if (c.dumpPending) {
        CabbirdDumpResultV1 result{sizeof(result)};
        if (!Succeeded(c.dump->state(c.dump->user, &result))) return;
        if (result.state == CABBIRD_DUMP_V1_RESULT_PENDING) return;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "dump " + std::string(kDumpFilters[c.dumpIndex]) + " done state=" +
                std::to_string(result.state) + " bytes=" + std::to_string(result.bytes_written) +
                " classes=" + std::to_string(result.class_count) + " faults=" +
                std::to_string(result.contained_faults) + " fields=" +
                std::to_string(result.field_count));
        c.dumpPending = false;
        ++c.dumpIndex;
        return;
    }
    if (c.dumpIndex >= static_cast<int>(std::size(kDumpFilters))) {
        c.dumpIndex = -1;
        return;
    }
    const std::string name(kDumpFilters[c.dumpIndex]);
    std::filesystem::path path = c.probeDirectory / ("probe_" + name + ".txt");
    std::wstring output = path.wstring();
    CabbirdDumpRequestV1 request{sizeof(request)};
    request.flags = CABBIRD_DUMP_V1_FIELDS | CABBIRD_DUMP_V1_METHODS;
    request.image_filter = nullptr;
    request.image_filter_size = 0;
    request.class_filter = name.c_str();
    request.class_filter_size = static_cast<std::uint32_t>(name.size());
    request.output_path = output.c_str();
    request.output_path_length = static_cast<std::uint32_t>(output.size());
    CabbirdDumpResultV1 result{sizeof(result)};
    const auto status = c.dump->run(c.dump->user, &request, &result);
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "dump " + name + " start status=" + std::to_string(status.code) + " state=" +
            std::to_string(result.state));
    c.dumpPending = true;
}

void ProbeMapManager(Context& c, Runtime& r) {
    if (c.mapNodeProbed) return;
    c.mapNodeProbed = true;
    try {
        WorldView view;
        std::string detail;
        if (!OpenWorld(r, view, detail)) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "mapnode probe: world unavailable " + detail);
            return;
        }
        const int scene = CurrentScene(r, view);
        Object* manager = view.storeManager ? view.storeManager : view.worldManager;
        if (manager == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "mapnode probe: manager null");
            return;
        }
        const auto& api = r.Api().v1;
        auto* managerClass = api.il2cpp_object_get_class(manager);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "mapnode probe: manager=" + std::string(r.Api().il2cpp_class_get_name(managerClass) ?
                r.Api().il2cpp_class_get_name(managerClass) : "?") +
            " scene=" + std::to_string(scene));
        std::string nodeMethods;
        void* iterator{};
        while (const auto* method = api.il2cpp_class_get_methods(managerClass, &iterator)) {
            const char* name = api.il2cpp_method_get_name(method);
            if (name == nullptr) continue;
            const std::string value(name);
            if (value.find("Node") == std::string::npos &&
                value.find("GetAll") == std::string::npos &&
                value.find("MapStore") == std::string::npos)
                continue;
            if (nodeMethods.size() > 1200) break;
            if (!nodeMethods.empty()) nodeMethods += ' ';
            nodeMethods += value + "/" +
                std::to_string(api.il2cpp_method_get_param_count(method));
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "mapnode probe methods: " +
            (nodeMethods.empty() ? std::string("none") : nodeMethods));

        const auto listCount = [&](Object* list) -> int {
            if (list == nullptr) return -1;
            try {
                auto* cls = api.il2cpp_object_get_class(list);
                const Method* count = r.TryMethod(cls, "get_Count", "System.Int32");
                if (count == nullptr) return -2;
                auto* boxed = r.Invoke(count, list);
                return boxed ? r.Value<std::int32_t>(boxed) : -2;
            } catch (...) {
                return -2;
            }
        };
        for (const char* name : {"GetAllNpcNode", "GetAllSpecialPetNode",
                                 "GetAllMythicalPetNode", "GetAllCollectionNode",
                                 "GetAllEnemyNode", "GetAllMonsterNode"}) {
            const Method* getList = r.TryMethod(managerClass, name, "@ref",
                {"System.Int32", "System.Boolean"});
            if (getList == nullptr) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    std::string("mapnode list ") + name + " missing");
                continue;
            }
            int mapId = scene;
            bool showAll = true;
            Object* list = r.Invoke(getList, manager, {&mapId, &showAll});
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("mapnode list ") + name + " count=" + std::to_string(listCount(list)));
        }
        const Method* getDict = r.TryMethod(managerClass, "GetMapNodeDic", "@ref",
            {"System.Int32", "System.Boolean"});
        if (getDict != nullptr) {
            int mapId = scene;
            bool showAll = true;
            Object* dict = r.Invoke(getDict, manager, {&mapId, &showAll});
            std::string dictClass = "null";
            if (dict != nullptr) {
                auto* cls = api.il2cpp_object_get_class(dict);
                const char* name = r.Api().il2cpp_class_get_name(cls);
                if (name != nullptr) dictClass = name;
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "mapnode dict class=" + dictClass + " count=" + std::to_string(listCount(dict)));
        } else {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "mapnode dict missing");
        }
        const Method* getByType = r.TryMethod(managerClass, "GetMapNodeListByType", "@ref",
            {"System.Int32", "Azur.Gameplay.MapManager.mapSievingType", "System.Boolean"});
        if (getByType != nullptr) {
            for (const char* typeName : {"kiboHabitat", "kiboGroup", "manyKiboAppear",
                                         "specialPet", "monsterBoss", "eliteBoss", "boss"}) {
                try {
                    int type = r.Enum("Azur.Gameplay.MapManager.mapSievingType", typeName);
                    int mapId = scene;
                    bool showAll = true;
                    Object* list = r.Invoke(getByType, manager, {&mapId, &type, &showAll});
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        std::string("mapnode type ") + typeName + " count=" +
                            std::to_string(listCount(list)));
                } catch (...) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        std::string("mapnode type ") + typeName + " enum missing");
                }
            }
        } else {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "mapnode GetMapNodeListByType missing");
        }
        // The map store's special-pet list is the smaller whole-map view the
        // plugin already reads; log its current count alongside the node lists.
        try {
            const Method* getStore = r.TryMethod(managerClass, "GetMapStore", "@ref");
            Object* store = getStore ? r.Invoke(getStore, manager) : nullptr;
            if (store == nullptr) {
                const Method* getStoreProp = r.TryMethod(managerClass, "get_mapStore", "@ref");
                store = getStoreProp ? r.Invoke(getStoreProp, manager) : nullptr;
            }
            if (store != nullptr) {
                auto* storeClass = api.il2cpp_object_get_class(store);
                Object* list{};
                for (const char* name : {"m_specialPets", "m_specialPets_sunc"}) {
                    if (auto* field = r.TryField(storeClass, name, "@ref")) {
                        list = r.Read<Object*>(store, field);
                        if (list != nullptr) break;
                    }
                }
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "mapnode store specialPets count=" + std::to_string(listCount(list)));
            }
        } catch (...) {}
        // Server-synchronized dynamic object cache. This is the map service's
        // view of objects the server currently tracks, not every table row.
        if (Object* map = view.map) {
            auto* mapClass = api.il2cpp_object_get_class(map);
            for (const char* name : {"GetDynamicObjects", "GetAllInActiveObj"}) {
                const Method* method = r.TryMethod(mapClass, name, "@ref", {});
                if (method == nullptr) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        std::string("mapservice ") + name + " missing");
                    continue;
                }
                Object* list = r.Invoke(method, map);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    std::string("mapservice ") + name + " count=" + std::to_string(listCount(list)));
            }
            const Method* getRemote = r.TryMethod(mapClass,
                "GetCachedRemoteDynamicObjectsIdByType", "@ref",
                {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
            if (getRemote == nullptr) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "mapservice GetCachedRemoteDynamicObjectsIdByType missing");
            } else {
                for (const char* typeName : {"FixedEnemies", "RandomEnemies", "AffixBoss"}) {
                    try {
                        int type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", typeName);
                        int mapId = scene;
                        Object* list = r.Invoke(getRemote, map, {&mapId, &type});
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            std::string("mapservice remote ") + typeName + " count=" +
                                std::to_string(listCount(list)));
                    } catch (...) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            std::string("mapservice remote ") + typeName + " enum missing");
                    }
                }
            }
            const Method* queryRemote = r.TryMethod(mapClass,
                "QueryRemoteDynamicObjectsIdByType", "@ref",
                {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
            if (queryRemote == nullptr) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "mapservice QueryRemoteDynamicObjectsIdByType missing");
            } else {
                for (const char* typeName : {"FixedEnemies", "RandomEnemies", "AffixBoss"}) {
                    try {
                        int type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", typeName);
                        int mapId = scene;
                        Object* list = r.Invoke(queryRemote, map, {&mapId, &type});
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            std::string("mapservice queryRemote ") + typeName + " count=" +
                                std::to_string(listCount(list)));
                    } catch (...) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            std::string("mapservice queryRemote ") + typeName + " enum missing");
                    }
                }
            }
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("mapnode probe exception: ") + error.what());
    } catch (...) {}
    std::vector<LiveEnemyGroup> liveGroups;
    int liveUnits = 0;
    double liveFarthest = 0.0;
    std::string liveError;
    if (CollectLiveEnemyGroups(r, 0.0, 0.0, liveGroups, liveUnits, liveFarthest, &liveError)) {
        double minX = std::numeric_limits<double>::max();
        double maxX = -std::numeric_limits<double>::max();
        double minZ = std::numeric_limits<double>::max();
        double maxZ = -std::numeric_limits<double>::max();
        for (const auto& group : liveGroups) {
            minX = std::min(minX, group.x);
            maxX = std::max(maxX, group.x);
            minZ = std::min(minZ, group.z);
            maxZ = std::max(maxZ, group.z);
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "enemy groups probe groups=" + std::to_string(liveGroups.size()) +
                " units=" + std::to_string(liveUnits) +
                " x=" + std::to_string(static_cast<int>(minX)) + ".." +
                    std::to_string(static_cast<int>(maxX)) +
                " z=" + std::to_string(static_cast<int>(minZ)) + ".." +
                    std::to_string(static_cast<int>(maxZ)));
        WorldView matchView;
        std::string matchDetail;
        if (OpenWorld(r, matchView, matchDetail) && matchView.map != nullptr) {
            Object* map = matchView.map;
            const int mapId = CurrentScene(r, matchView);
            std::set<int> liveIds;
            for (const auto& group : liveGroups) liveIds.insert(group.objectId);
            auto* mapClass = r.Api().v1.il2cpp_object_get_class(map);
            const Method* getIds = r.TryMethod(mapClass, "GetObjectsIdByType", "@ref",
                {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
            if (getIds != nullptr) {
                for (const char* typeName : {"FixedEnemies", "RandomEnemies"}) {
                    try {
                        int type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", typeName);
                        int sceneArg = mapId;
                        Object* ids = r.Invoke(getIds, map, {&sceneArg, &type});
                        int total = 0;
                        int matched = 0;
                        for (Object* item : r.Items(ids)) {
                            ++total;
                            const int id = r.Value<std::int32_t>(item);
                            if (liveIds.count(id) != 0) ++matched;
                        }
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            std::string("enemy groups static match ") + typeName +
                                " total=" + std::to_string(total) +
                                " live=" + std::to_string(matched));
                    } catch (...) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            std::string("enemy groups static match ") + typeName +
                                " unavailable");
                    }
                }
            }
        }
    } else {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "enemy groups probe unavailable reason=" + liveError);
    }
}

void TickPlanAItem(Context& c, Runtime& r, const Settings& s, Clock::time_point now) {
    if (!c.planAItemPending || now < c.planAItemAt) return;
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* getAoi = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
        Object* aoi = getAoi ? r.Invoke(getAoi) : nullptr;
        if (aoi == nullptr) {
            c.planAItemPending = false;
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA item: AOI unavailable");
        } else {
            auto* aoiClass = r.Api().v1.il2cpp_object_get_class(aoi);
            const Method* getItem = r.TryMethod(aoiClass, "GetAOIItem", "@ref",
                {"System.Int32"});
            auto probe = c.planAItemId;
            Object* item = getItem ? r.Invoke(getItem, aoi, {&probe}) : nullptr;
            if (item == nullptr && c.planARetries < 20) {
                ++c.planARetries;
                c.planAItemAt = now + std::chrono::milliseconds(250);
                return;
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("planA item=") + (item ? "yes" : "no"));
            if (item != nullptr) {
                Object* userData = r.Read<Object*>(item, "m_UserData",
                    "Azur.Gameplay.Units.World.WorldInstanceCreationData");
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    std::string("planA userData=") + (userData ? "yes" : "no"));
                if (userData != nullptr) {
                    if (const Method* createWorld = r.TryMethod(kManager, "CreateWorldEntity",
                            "System.Int32",
                            {"Azur.Gameplay.Units.World.WorldInstanceCreationData",
                             "YooAsset.LoadPriority"}, true)) {
                        int priority = 0;
                        auto* created = r.Invoke(createWorld, nullptr, {&userData, &priority});
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "planA CreateWorldEntity result=" +
                                std::to_string(created ? r.Value<std::int32_t>(created) : 0));
                    }
                }
            }
            c.planAItemPending = false;
        }
    } catch (const std::exception& error) {
        c.planAItemPending = false;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("planA item exception: ") + error.what());
    } catch (...) {
        c.planAItemPending = false;
    }
    if (s.planATestOnly != 0) {
        c.running.store(false, std::memory_order_release);
        c.phase = Phase::Idle;
        c.current = "planA test done";
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA test finished, loop stopped");
    }
}

void ProbeWorldTable(Context& c, Runtime& r) {
    if (c.tableProbed) return;
    c.tableProbed = true;
    try {
        auto* tableClass = r.Class("Azur.Gameplay.Table.TDWorldmapTable");
        if (tableClass == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "table probe: class missing");
            return;
        }
        const Method* getData = r.TryMethod(tableClass, "GetData",
            "Azur.Gameplay.Table.TDWorldmap", {"System.Int32", "System.Int32"}, true);
        if (getData == nullptr)
            getData = r.TryMethod(tableClass, "GetData", "@ref",
                {"System.Int32", "System.Int32"}, true);
        if (getData == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "table probe: GetData missing");
            return;
        }
        for (int order = 0; order < 2; ++order) {
            int first = order == 0 ? 100 : 200507;
            int second = order == 0 ? 200507 : 100;
            Object* row = r.Invoke(getData, nullptr, {&first, &second});
            if (row == nullptr) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "table probe order=" + std::to_string(order) + " row=null");
                continue;
            }
            auto* rowClass = r.Api().v1.il2cpp_object_get_class(row);
            int expand = 0;
            int spawner = 0;
            int id = 0;
            if (const Method* getter = r.TryMethod(rowClass, "get_expandId", "System.Int32", {})) {
                auto* boxed = r.Invoke(getter, row, {});
                expand = boxed ? r.Value<std::int32_t>(boxed) : 0;
            }
            if (const Method* getter = r.TryMethod(rowClass, "get_spawnerId", "System.Int32", {})) {
                auto* boxed = r.Invoke(getter, row, {});
                spawner = boxed ? r.Value<std::int32_t>(boxed) : 0;
            }
            if (const Method* getter = r.TryMethod(rowClass, "get_id", "System.Int32", {})) {
                auto* boxed = r.Invoke(getter, row, {});
                id = boxed ? r.Value<std::int32_t>(boxed) : 0;
            }
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "table probe order=" + std::to_string(order) + " id=" + std::to_string(id) +
                    " expand=" + std::to_string(expand) + " spawner=" + std::to_string(spawner));
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("table probe exception: ") + error.what());
    } catch (...) {}
}

void TryCreateEnemy(Context& c, Runtime& r, Clock::time_point now) {
    if (c.planAEnemyAttempted) return;
    c.planAEnemyAttempted = true;
    try {
        auto* worldClass = r.Class(kWorldClass);
        const Method* getAoi = r.TryMethod(worldClass, "get_AOI", "@ref", {}, true);
        Object* aoi = getAoi ? r.Invoke(getAoi) : nullptr;
        if (aoi == nullptr) return;
        auto* aoiClass = r.Api().v1.il2cpp_object_get_class(aoi);
        const Method* create = r.TryMethod(aoiClass, "CreateEnemy", "System.Int32",
            {"Lens.Gameplay.Modules.Azur.EnemyUnitKey",
             "UnityEngine.Vector3",
             "System.Int32",
             "System.Action<System.Int32,System.Int32>",
             "System.Action<System.Int32,System.Int32>",
             "System.Action&",
             "YooAsset.LoadPriority",
             "System.Func<System.ValueTuple<System.Boolean,YooAsset.LoadPriority>>",
             "System.Single",
             "System.Boolean",
             "Lens.Gameplay.Modules.Azur.EAOIItemCreateSource",
             "System.Int32",
             "System.Boolean",
             "Azur.Gameplay.World.Service.Map.ESvrObjPresenceState",
             "System.Boolean"}, false);
        if (create == nullptr) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA CreateEnemy method missing");
            return;
        }
        int objType = r.Enum("Protocal.Cs.FightObjType", "FOMonster");
        int source = 0;
        int presence = 0;
        try { source = r.Enum("Lens.Gameplay.Modules.Azur.EAOIItemCreateSource", "WorldMap"); } catch (...) {}
        try { presence = r.Enum("Azur.Gameplay.World.Service.Map.ESvrObjPresenceState", "Appear"); } catch (...) {}
        std::array<std::uint8_t, 16> key{};
        int objId = c.planAObjectId;
        int objIndex = 0;
        {
            WorldView view;
            std::string detail;
            if (OpenWorld(r, view, detail)) {
                auto* mapClass = r.Api().v1.il2cpp_object_get_class(view.map);
                if (const Method* getServer = r.TryMethod(mapClass, "GetServerData", "@ref",
                        {"System.Int32"})) {
                    auto idArg = objId;
                    Object* data = r.Invoke(getServer, view.map, {&idArg});
                    if (data != nullptr) {
                        auto* dataClass = r.Api().v1.il2cpp_object_get_class(data);
                        if (auto* field = r.TryField(dataClass, "<objIndex>k__BackingField",
                                "System.UInt32")) {
                            objIndex = static_cast<int>(r.Read<std::uint32_t>(data, field));
                        }
                    }
                }
            }
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "planA server objIndex=" + std::to_string(objIndex));
        std::memcpy(key.data() + 0, &objType, sizeof(objType));
        std::memcpy(key.data() + 4, &objId, sizeof(objId));
        std::memcpy(key.data() + 8, &objIndex, sizeof(objIndex));
        Vector3 pos = c.planAPos;
        int config = c.planAConfig;
        void* nullArg = nullptr;
        int priority = 0;
        float zero = 0.f;
        int zeroInt = 0;
        bool falseArg = false;
        bool trueArg = true;
        auto* boxed = r.Invoke(create, aoi,
            {key.data(), &pos, &config, &nullArg, &nullArg, &nullArg, &priority, &nullArg,
             &zero, &falseArg, &source, &zeroInt, &falseArg, &presence, &trueArg});
        const int created = boxed ? r.Value<std::int32_t>(boxed) : 0;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "planA CreateEnemy result=" + std::to_string(created));
        if (created > 0) {
            c.planACreatedId = created;
            c.planAEntityPending = true;
            c.planAEntityRetries = 0;
            c.planAEntityAt = now + std::chrono::milliseconds(500);
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("planA CreateEnemy exception: ") + error.what());
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA CreateEnemy exception");
    }
}

void TickPlanAEntity(Context& c, Runtime& r, const Settings& s, Clock::time_point now) {
    if (!c.planAEntityPending || now < c.planAEntityAt) return;
    try {
        const Method* getEntity = r.TryMethod(kManager, "GetEntity", "@ref",
            {"System.Int32"}, true);
        if (getEntity == nullptr)
            getEntity = r.TryMethod(kManager, "GetEntity", "@ref", {"System.Int32"});
        int createdArg = c.planACreatedId;
        Object* entity = getEntity ? r.Invoke(getEntity, nullptr, {&createdArg}) : nullptr;
        if (entity == nullptr && c.planAEntityRetries < 20) {
            ++c.planAEntityRetries;
            c.planAEntityAt = now + std::chrono::milliseconds(250);
            return;
        }
        if (entity == nullptr && !c.planAEnemyAttempted) {
            TryCreateEnemy(c, r, now);
            return;
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("planA entity=") + (entity ? "yes" : "no"));
        if (entity != nullptr) {
            bool allowed = false;
            try {
                Access access(r, c.bossTable);
                for (const auto& info : access.Monsters()) {
                    if (info.id != c.planACreatedId) continue;
                    allowed = info.category != Category::Protected && !info.variant;
                    break;
                }
            } catch (...) {}
            if (allowed) {
                std::vector<std::int32_t> ids{c.planACreatedId};
                const auto strike = c.aura.Strike(r.Api(), ids, 32);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "planA strike error=" + (strike.error.empty() ? "none" : strike.error));
                SettleStruck(c, r, now);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "planA kills=" + std::to_string(c.kills.load(std::memory_order_relaxed)));
            } else {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    "planA strike skipped: protected, variant or entity unavailable");
            }
        }
        c.planAEntityPending = false;
        if (s.planATestOnly != 0) {
            c.running.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            c.current = "planA test done";
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "planA test finished, loop stopped");
        }
    } catch (const std::exception& error) {
        c.planAEntityPending = false;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("planA entity exception: ") + error.what());
    } catch (...) {
        c.planAEntityPending = false;
    }
}

// Read-only protection audit. It answers three questions that a game data
// update can change without touching the plugin binary:
//   1. do the rarity getters the protection depends on still resolve?
//   2. which EMonsterSpecialType values does this build define?
//   3. which loaded entities carry a rarity marker, and did they all end up
//      flagged as variants (so they can never be a damage target)?
// It never strikes, teleports or writes game state. Returns true once it saw
// entities, so the caller can stop retrying.
bool AuditProtection(Context& c, Runtime& r) {
    std::string enumText;
    for (const char* name : {"Color", "Flash", "FlashAndColor", "Colorful", "FlashAndColorful"}) {
        enumText += ' ';
        enumText += name;
        enumText += '=';
        try {
            enumText += std::to_string(r.Enum(kSpecialType, name));
        } catch (...) {
            enumText += "missing";
        }
    }
    int monsters = 0;
    int variants = 0;
    int protectedPets = 0;
    int unreadable = 0;
    int marked = 0;
    int rareSpecies = 0;
    int unprotectedRare = 0;
    std::uint32_t rarityThreshold = 0;
    std::string detail;
    try {
        Access access(r, c.bossTable);
        rarityThreshold = access.RarePetRarity();
        const auto infos = access.Monsters();
        monsters = static_cast<int>(infos.size());
        for (const auto& info : infos) {
            const bool hasMark = info.variant || info.special != 0 || info.specialParam != 0 ||
                info.colorful != 0 || info.flash;
            if (info.category == Category::Protected) ++protectedPets;
            if (info.variant) ++variants;
            if (!info.rarityReadable) ++unreadable;
            if (hasMark) ++marked;
            const auto rarity = access.SpeciesRarity(info.petId);
            if (rarity >= 8) {
                ++rareSpecies;
                // "没有进保护名单": the game marks the species rare but neither the
                // pet-id list nor the rarity threshold keeps it out of damage.
                if (!info.rareSpecies) ++unprotectedRare;
            }
            if (hasMark && detail.size() < 1200) {
                detail += " [pet=" + std::to_string(info.petId) +
                    " r=" + std::to_string(rarity) +
                    " s=" + std::to_string(info.special) +
                    " sp=" + std::to_string(info.specialParam) +
                    " c=" + std::to_string(info.colorful) +
                    " f=" + std::to_string(info.flash ? 1 : 0) +
                    " v=" + std::to_string(info.variant ? 1 : 0) +
                    " cat=" + std::to_string(static_cast<int>(info.category)) + "]";
            }
        }
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            std::string("protection audit failed: ") + error.what());
        return true;
    }
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "protection audit monsters=" + std::to_string(monsters) +
            " variants=" + std::to_string(variants) +
            " protected=" + std::to_string(protectedPets) +
            " unreadable=" + std::to_string(unreadable) +
            " marked=" + std::to_string(marked) +
            " rarePetRarity=" + std::to_string(rarityThreshold) +
            " rareSpecies=" + std::to_string(rareSpecies) +
            " unprotectedRare=" + std::to_string(unprotectedRare) +
            " enum" + enumText);
    if (!detail.empty())
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "protection audit marks" + detail);
    return monsters > 0;
}

// One-shot shape probe for the pet table. Species-rarity protection needs
// TDPetTable.GetData -> TDPet.petrare; when that read fails the protection is
// silently weaker, so the shape has to be visible in the log instead of guessed.
void ProbePetTable(Context& c, Runtime& r) {
    const auto& api = r.Api();
    const auto& v = api.v1;
    // Which types in this build carry a "TDPet" name.
    std::string types;
    int listed = 0;
    std::size_t scanned = 0;
    try {
        auto* domain = v.il2cpp_domain_get();
        std::size_t count{};
        const auto** assemblies = domain ? v.il2cpp_domain_get_assemblies(domain, &count) : nullptr;
        for (std::size_t i{}; assemblies && i < count && listed < 24 && scanned < 400000; ++i) {
            const auto* image = v.il2cpp_assembly_get_image(assemblies[i]);
            if (image == nullptr || api.il2cpp_image_get_class_count == nullptr ||
                api.il2cpp_image_get_class == nullptr) continue;
            const auto classes = api.il2cpp_image_get_class_count(image);
            for (std::size_t j{}; j < classes && listed < 24 && scanned < 400000; ++j, ++scanned) {
                auto* cls = api.il2cpp_image_get_class(image, j);
                if (cls == nullptr) continue;
                const char* name = api.il2cpp_class_get_name(cls);
                if (name == nullptr) continue;
                const std::string className(name);
                if (className.find("TDPet") == std::string::npos) continue;
                types += " ";
                types += className;
                ++listed;
            }
        }
    } catch (...) {
        types += " <scan failed>";
    }
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "petprobe types" + types + " scanned=" + std::to_string(scanned));
    // The two names the rarity read depends on.
    const auto describe = [&](const char* full) {
        std::string text = std::string("petprobe class ") + full + "=";
        try {
            auto* cls = r.Class(full);
            text += "ok";
            if (auto* field = v.il2cpp_class_get_field_from_name(cls, "petrare"))
                text += " petrare_field=found";
            else
                text += " petrare_field=missing";
            // Method shapes: name/params -> return type.
            void* iterator{};
            int count{};
            text += " methods";
            while (const auto* method = v.il2cpp_class_get_methods(cls, &iterator)) {
                if (method == nullptr || count >= 40) break;
                const char* name = v.il2cpp_method_get_name(method);
                if (name == nullptr) continue;
                ++count;
                text += " ";
                text += name;
                text += "/";
                text += std::to_string(v.il2cpp_method_get_param_count(method));
                if (const auto* ret = v.il2cpp_method_get_return_type(method))
                    text += "->" + r.TypeName(ret);
            }
        } catch (const std::exception& error) {
            text += std::string("fail(") + error.what() + ")";
        } catch (...) {
            text += "fail";
        }
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, text);
    };
    describe("Azur.Gameplay.Table.TDPetTable");
    describe("Azur.Gameplay.Table.TDPet");
    // The two members the rarity read actually needs, reported by name so a
    // missing or renamed member is visible instead of silently yielding -1.
    try {
        auto* table = r.Class("Azur.Gameplay.Table.TDPetTable");
        if (const auto* get = r.TryMethod(table, "GetData", "Azur.Gameplay.Table.TDPet",
                {"System.Int32", "System.Boolean"}, true))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "petprobe GetData=ok static");
        else
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "petprobe GetData=missing");
        auto* pet = r.Class("Azur.Gameplay.Table.TDPet");
        if (const auto* rarity = r.TryMethod(pet, "get_petrare", "System.Int32"))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "petprobe get_petrare=ok");
        else
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "petprobe get_petrare=missing");
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("petprobe member check failed: ") + error.what());
    }
    // Do the two protected species still exist in this build's pet table? A
    // data update can retire or renumber a species; -1 would mean the hardcoded
    // pet id no longer resolves to a row.
    try {
        Access access(r, c.bossTable);
        std::string ids;
        for (const std::int32_t pet : {500220, 500313, 500368})
            ids += " " + std::to_string(pet) + "=" + std::to_string(access.SpeciesRarity(pet));
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "petprobe petrare" + ids);
    } catch (const std::exception& error) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            std::string("petprobe petrare failed: ") + error.what());
    }
}

CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api == nullptr || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        TickFieldDumps(c);
        if (!c.probed) {
            c.probed = true;
            try {
                Runtime probe(*api, &c.cache);
                const bool developer = c.ui != nullptr && c.ui->developer_mode_enabled != nullptr &&
                    c.ui->developer_mode_enabled(c.ui->user) != 0;
                if (developer || !c.forcedProbeDone) {
                    c.forcedProbeDone = true;
                    ProbeApi(c, probe);
                    ProbeMapManager(c, probe);
                    ReadAoiCoverage(c, probe);
                }
                c.hookAttempted = true;
                if (c.hooks != nullptr) {
                    const bool active = InstallDeathHook(c, probe);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        active ? "death event hook active" : "death event hook unavailable, using aliveState fallback");
                    const bool presence = InstallPresenceHook(c, probe);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        presence ? "presence hook active" : "presence hook unavailable");
                    const bool story = InstallStoryHook(c, probe);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        story ? "boss story hook active" : "boss story hook unavailable");
                }
            } catch (...) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "PROBE failed");
            }
        }

        // Retry the protection audit a few times after load: the first ticks
        // can run before any entity is streamed in, and an empty map proves
        // nothing about readability. Samples continue while a sweep loads more
        // entities, then stop, so the log stays bounded.
        if (!c.rarityAuditDone) {
            const auto auditNow = Clock::now();
            if (c.rarityAuditAt == Clock::time_point{} || auditNow >= c.rarityAuditAt) {
                ++c.rarityAuditAttempts;
                c.rarityAuditAt = auditNow + std::chrono::seconds(30);
                try {
                    Runtime auditRuntime(*api, &c.cache);
                    if (!c.petTableProbed) {
                        c.petTableProbed = true;
                        ProbePetTable(c, auditRuntime);
                    }
                    if (AuditProtection(c, auditRuntime)) ++c.rarityAuditSamples;
                    if (c.rarityAuditSamples >= 12 || c.rarityAuditAttempts >= 40)
                        c.rarityAuditDone = true;
                } catch (const std::exception& error) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        std::string("protection audit threw: ") + error.what());
                    c.rarityAuditDone = true;
                }
            }
        }

        if (c.stopCleanupRequested.exchange(false, std::memory_order_acq_rel)) {
            Runtime cleanup(*api, &c.cache);
            RestorePresenceScan(c, cleanup);
            c.presenceTargetValid.store(false, std::memory_order_release);
            c.presenceActive = false;
            c.aoiTargetValid = false;
            c.aoiPending = false;
            RestoreAoiScale(c, cleanup);
            const auto player = ReadPlayer(c.player);
            const bool useSnapshot = c.ordinarySnapshotValid;
            const double tx = useSnapshot ? c.ordinarySnapshotPos[0] : player.position[0];
            const double ty = useSnapshot ? c.ordinarySnapshotPos[1] : player.position[1];
            const double tz = useSnapshot ? c.ordinarySnapshotPos[2] : player.position[2];
            if (PlayerValid(player) || useSnapshot)
                MoveAoi(c, cleanup, tx, ty, tz);
            if (useSnapshot && PlayerValid(player) && c.teleport != nullptr &&
                c.teleport->teleport != nullptr) {
                const double dx = player.position[0] - tx;
                const double dy = player.position[1] - ty;
                const double dz = player.position[2] - tz;
                if (dx * dx + dy * dy + dz * dz > 0.25) {
                    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
                    request.entity_id = player.entity_id;
                    request.position[0] = static_cast<float>(tx);
                    request.position[1] = static_cast<float>(ty);
                    request.position[2] = static_cast<float>(tz);
                    if (Succeeded(c.teleport->teleport(c.teleport->user, &request)))
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "loop stopped: ordinary position restore teleported");
                }
            }
            c.ordinarySnapshotValid = false;
            c.restoreActive = false;
            c.stageOrdinary = false;
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "loop stopped: presence cleared, AOI restored");
        }
        if (c.pendingStoryDelegate.load(std::memory_order_acquire) != 0) {
            Runtime storyRuntime(*api, &c.cache);
            ProcessSuppressedStory(c, storyRuntime, api);
        }
        const int attemptedStory =
            c.storySuppressAttemptedId.load(std::memory_order_acquire);
        const int suppressedStory = c.storySuppressedId.load(std::memory_order_acquire);
        if (attemptedStory > 0 && suppressedStory != attemptedStory &&
            attemptedStory != c.storySuppressFailedLoggedId) {
            c.storySuppressFailedLoggedId = attemptedStory;
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "boss story suppress failed id=" + std::to_string(attemptedStory));
        }
        if (!c.storyTableProbed) {
            Runtime boot(*api, &c.cache);
            const auto bootNow = Clock::now();
            if (bootNow >= c.storyTableProbeAt) {
                c.storyTableProbeAt = bootNow + std::chrono::seconds(5);
                c.storyTableProbed = ProbeStoryTable(c, boot);
            }
        }
        if (!c.running.load(std::memory_order_acquire)) return Ok();
        if (!c.auraError.empty()) {
            ReportError(c, c.auraError);
            c.running.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            return Ok();
        }
        if (c.points.empty()) {
            ReportError(c, "assets/data/kibo_points.tsv has no spawn point");
            c.running.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            return Ok();
        }
        Settings settings;
        { std::scoped_lock guard(c.lock); settings = c.settings; }
        Runtime runtime(*api, &c.cache);
        const auto now = Clock::now();
        if (!c.countMappingProbed && now >= c.countMappingProbeAt) {
            ++c.countMappingProbeAttempts;
            c.countMappingProbeAt = now + std::chrono::seconds(10);
            if (ProbeEnemyCountMapping(c, runtime) ||
                c.countMappingProbeAttempts >= 6)
                c.countMappingProbed = true;
        }
        TickPlanAItem(c, runtime, settings, now);
        TickPlanAEntity(c, runtime, settings, now);
        if (c.running.load(std::memory_order_acquire)) {
            if (c.stageOrdinary && settings.ordinary != 0) {
                const float ordinaryScale = OrdinaryAoiScale(settings);
                if (!c.aoiScaleApplied && ordinaryScale != 1.f)
                    ApplyAoiScale(c, runtime, ordinaryScale);
            } else if (!c.stageOrdinary && c.aoiScaleApplied) {
                RestoreAoiScale(c, runtime);
            }
        }
        if (c.running.load(std::memory_order_acquire)) TickAoiBenchmark(c, runtime, settings, now);
        if (c.hooks != nullptr &&
            (!c.deathHookActive.load(std::memory_order_acquire) ||
             !c.presenceHookActive.load(std::memory_order_acquire) ||
             !c.storyHookActive.load(std::memory_order_acquire)) &&
            now >= c.hookRetryAt) {
            c.hookRetryAt = now + std::chrono::seconds(5);
            Runtime hookRuntime(*api, &c.cache);
            if (InstallDeathHook(c, hookRuntime))
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "death event hook active (retry)");
            if (!c.presenceHookActive.load(std::memory_order_acquire) &&
                InstallPresenceHook(c, hookRuntime))
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "presence hook active (retry)");
            if (!c.storyHookActive.load(std::memory_order_acquire) &&
                InstallStoryHook(c, hookRuntime))
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "boss story hook active (retry)");
        }
        // A map transfer unloads the controlling hero for a while, so the
        // switch and the respawn wait do not need a readable player.
        switch (c.phase) {
            case Phase::Switch: TickSwitch(c, runtime, now); return Ok();
            case Phase::Wait:
                if (now >= c.waitUntil) {
                    BeginNextRound(c, settings, now);
                }
                return Ok();
            default: break;
        }
        const auto player = ReadPlayer(c.player);
        if (!PlayerValid(player)) {
            c.current = "waiting for the controlling hero";
            return Ok();
        }
        switch (c.phase) {
            case Phase::Idle: break;
            case Phase::Scan: TickScan(c, runtime, settings, player, now); break;
            case Phase::Travel: TickTravel(c, runtime, settings, player, now); break;
            case Phase::Settle: TickSettle(c, runtime, settings, player, now); break;
            case Phase::Kill: TickKill(c, runtime, *api, settings, player, now); break;
            case Phase::Restore: TickRestore(c, runtime, settings, player, now); break;
            default: break;
        }
        return Ok();
    } catch (const std::exception& error) {
        ReportError(c, error.what());
        c.phase = Phase::Scan;
        c.nextScan = Clock::now() + std::chrono::seconds(3);
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        ReportError(c, "game tick failed");
        c.phase = Phase::Scan;
        c.nextScan = Clock::now() + std::chrono::seconds(3);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.il2cpp == nullptr || c.il2cpp->with_runtime_v2 == nullptr) return;
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, Tick, &c));
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

std::string PhaseName(Context& c, Phase phase) {
    switch (phase) {
        case Phase::Idle: return c.text.Text("phase.idle", "Idle");
        case Phase::Scan: return c.text.Text("phase.scan", "Scanning the map");
        case Phase::Travel: return c.text.Text("phase.travel", "Traveling");
        case Phase::Settle: return c.text.Text("phase.settle", "Waiting for entities");
        case Phase::Kill: return c.text.Text("phase.kill", "Clearing");
        case Phase::Switch: return c.text.Text("phase.switch", "Switching map");
        case Phase::Wait: return c.text.Text("phase.wait", "Waiting to rescan");
        case Phase::Restore: return c.text.Text("phase.restore", "Restoring ordinary position");
    }
    return {};
}

std::string SceneName(Context& c, int scene) {
    if (scene == 100) return c.text.Text("scene.100", "Newbud Valley");
    if (scene == 101) return c.text.Text("scene.101", "Ferris City-State");
    return std::to_string(scene);
}

std::string StageName(Context& c, Stage stage) {
    switch (stage) {
        case Stage::Cluster: return c.text.Text("stage.cluster", "Cluster");
        case Stage::Lone: return c.text.Text("stage.lone", "Lone group");
        case Stage::Route: return c.text.Text("stage.route", "Route point");
    }
    return {};
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (ui == nullptr || c.windows == nullptr || c.window.id == 0) return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End {
            Context& c;
            ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); }
        } end{c};
        if (!visible) return;
        Settings settings;
        { std::scoped_lock guard(c.lock); settings = c.settings; }
        const Settings before = settings;
        const bool running = c.running.load(std::memory_order_acquire);
        const std::string toggle = running
            ? c.text.Text("button.stop", "Stop")
            : c.text.Text("button.start", "Start");
        if (ui->button(ui->user, StringView(toggle), 0, 0) != 0) {
            c.running.store(!running, std::memory_order_release);
            c.lastError.clear();
            if (!running) {
                c.waitUntil = Clock::time_point{};
                c.phase = Phase::Idle;
                c.kills.store(0, std::memory_order_relaxed);
                c.butterflyKills.store(0, std::memory_order_relaxed);
                c.batKills.store(0, std::memory_order_relaxed);
                c.otherKills.store(0, std::memory_order_relaxed);
                c.bossKills.store(0, std::memory_order_relaxed);
                c.struck.clear();
                c.killedIds.clear();
                c.killedUuids.clear();
                c.stopCleanupRequested.store(true, std::memory_order_release);
            }
            if (!running) {
                for (auto& done : c.done) done = false;
                for (auto& remain : c.bossRemain) remain = false;
                c.ordinarySnapshotValid = false;
                c.restoreActive = false;
                c.stageOrdinary = false;
                c.sweepPositions.clear();
                c.passStarted = Clock::now();
                c.passKilled = false;
                c.lastKillAt = Clock::time_point{};
                c.deathCounted.clear();
                c.planAAttempted = false;
                c.planAItemPending = false;
                c.planAItemId = 0;
                c.planARetries = 0;
                c.planAEntityPending = false;
                c.planACreatedId = 0;
                c.planAEntityRetries = 0;
                c.snapshotAttempted = false;
                c.route.clear();
                c.cursor = 0;
                c.groupsDone = 0;
                c.benchActive = false;
                c.benchDone = false;
                c.benchBest = 1;
                c.benchBestEntities = 0;
                const auto selected = SelectedScenes(settings);
                int startScene = c.currentScene;
                if (std::find(selected.begin(), selected.end(), startScene) == selected.end())
                    startScene = selected.empty() ? 0 : selected.front();
                c.loopStartScene = startScene;
                c.roundStarted = Clock::now();
                c.phase = Phase::Scan;
                c.nextScan = Clock::now();
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    c.text.Text("log.started", "Global Extermination started"));
            } else {
                c.phase = Phase::Idle;
                c.travel.active = false;
                c.switching.active = false;
                c.waitUntil = Clock::time_point{};
                c.roundStarted = Clock::time_point{};
                ReleaseHold(c);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    c.text.Text("log.stopped", "Global Extermination stopped"));
            }
        }
        ui->separator(ui->user);
        // Status on the left, shared/AOI settings in the upper-right panel.
        if (ui->begin_table(ui->user, StringView("global-extermination.top"), 2,
                CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0.f, 0.f)) {
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user);
            ui->text(ui->user, StringView(
                Format(c, "status.phase", "Phase: {0}", {PhaseName(c, c.phase)})));
            {
                const auto scene = c.routeScene != 0 ? c.routeScene : c.currentScene;
                ui->text(ui->user, StringView(
                    Format(c, "status.map", "Map: {0}", {SceneName(c, scene)})));
            }
            if (!c.route.empty()) {
                const auto cursor = std::to_string(std::min(c.cursor + 1, c.route.size()));
                const auto total = std::to_string(c.route.size());
                const auto done = std::to_string(c.groupsDone.load(std::memory_order_relaxed));
                ui->text(ui->user, StringView(Format(c, "status.route",
                    "Spot {0}/{1}, groups cleared {2}", {cursor, total, done})));
                if (c.phase != Phase::Wait) {
                    const auto index = std::min(c.cursor, c.route.size() - 1);
                    ui->text(ui->user, StringView(Format(c, "status.stage", "Stage: {0}",
                        {StageName(c, c.route[index].stage)})));
                }
            }
            ui->text(ui->user, StringView(Format(c, "status.kills", "Kills: {0}",
                {std::to_string(c.kills.load(std::memory_order_relaxed))})));
            ui->text(ui->user, StringView(Format(c, "status.boss_kills", "Chief kills: {0}",
                {std::to_string(c.bossKills.load(std::memory_order_relaxed))})));
            {
                const auto source = c.lastSource == 1
                    ? c.text.Text("source.runtime", "runtime list")
                    : c.text.Text("source.static", "static table");
                const auto groups = std::to_string(c.route.empty() ? 0 : c.route.size());
                const auto entities = std::to_string(c.lastEntities);
                const auto targets = std::to_string(c.lastTargets);
                ui->text(ui->user, StringView(Format(c, "status.scan",
                    "Scan: {0}, {1} groups, {2} entities, {3} targets",
                    {source, groups, entities, targets})));
            }
            if (c.phase == Phase::Wait) {
                const auto wait = std::chrono::duration_cast<std::chrono::seconds>(
                    c.waitUntil - Clock::now());
                ui->text(ui->user, StringView(Format(c, "status.wait", "Rescan in {0} s",
                    {std::to_string(std::max<long long>(0, wait.count()))})));
            }
            if (c.phase == Phase::Switch) {
                ui->text(ui->user, StringView(Format(c, "status.switching", "Switching to {0}",
                    {SceneName(c, c.switching.target)})));
            }
            if (!c.current.empty()) ui->text(ui->user, StringView(c.current));
            ui->text_wrapped(ui->user, StringView(c.text.Text("notice.text",
                "注意事项：本游戏优化较差且存在内存泄漏，停止循环后需大退游戏才能重新看到特殊奇波（长时间击杀会导致客户端奇波对象生成异常）。实测每天可获得特殊奇波 15 只（凌晨4:00后杀图）。")));

            ui->table_next_column(ui->user);
            std::uint32_t aoiScale = static_cast<std::uint32_t>(
                std::clamp(std::lround(settings.aoiScale), 1L, 18L));
            if (ui->input_uint32(ui->user,
                    StringView(c.text.Text("settings.aoi_scale", "AOI load scale")),
                    &aoiScale, 1, 18) != 0)
                settings.aoiScale = static_cast<float>(aoiScale);
            ui->checkbox(ui->user,
                StringView(c.text.Text("settings.aoi_scan", "AOI scan without teleport")),
                &settings.aoiScan);
            ui->slider_float(ui->user,
                StringView(c.text.Text("settings.kill_interval", "Kill pass interval (s)")),
                &settings.killInterval, 0.2f, 2.f);
            std::uint32_t maxHits = static_cast<std::uint32_t>(settings.maxHits);
            ui->input_uint32(ui->user,
                StringView(c.text.Text("settings.max_hits", "Hits per target")), &maxHits, 1, 8);
            settings.maxHits = static_cast<int>(std::clamp<std::uint32_t>(maxHits, 1, 64));
            ui->slider_float(ui->user,
                StringView(c.text.Text("settings.respawn_wait", "Respawn wait (s)")),
                &settings.respawnWait, 60.f, 900.f);
            ui->slider_float(ui->user,
                StringView(c.text.Text("settings.rescan_interval", "Rescan interval (s)")),
                &settings.rescanInterval, 5.f, 120.f);
            // Under the rescan interval, label on the left of the slider.
            ui->text(ui->user, StringView(c.text.Text("settings.rarity_settle_label",
                "等待奇波加载 秒")));
            ui->same_line(ui->user, 0.f, -1.f);
            ui->set_next_item_width(ui->user, 190.f);
            ui->slider_float(ui->user, StringView("##rarity-settle"),
                &settings.raritySettle, 0.f, kMaxRaritySettle);
            ui->text_wrapped(ui->user, StringView(c.text.Text("settings.rarity_settle_hint",
                "每个奇波实体首次出现后，等这么久才开始攻击。默认 1.0 秒；若发现特殊奇波被误杀，可调高到 1.5 - 3 秒")));
            ui->end_table(ui->user);
        }
        ui->separator(ui->user);
        ui->text(ui->user, StringView(c.text.Text("settings.route", "Route")));
        {
            const std::string fullLabel =
                c.text.Text("settings.route_full", "Whole-map route") + "##route-full";
            const std::string quickLabel =
                c.text.Text("settings.route_quick", "Butterfly/bat route") + "##route-quick";
            const auto selectTab = [&](const std::string& label, bool selected) {
                if (ui->button_selected != nullptr)
                    return ui->button_selected(ui->user, StringView(label), 0, 0,
                        selected ? 1 : 0, 1) != 0;
                return ui->button(ui->user,
                    StringView((selected ? "> " : "") + label), 0, 0) != 0;
            };
            if (selectTab(fullLabel, settings.routeMode == 0)) settings.routeMode = 0;
            ui->same_line(ui->user, 0, -1);
            if (selectTab(quickLabel, settings.routeMode == 1)) settings.routeMode = 1;
        }
        if (settings.routeMode == 1) {
            ui->text(ui->user, StringView(Format(c, "status.species",
                "Butterfly {0} | bat {1} | other {2}",
                {std::to_string(c.butterflyKills.load(std::memory_order_relaxed)),
                    std::to_string(c.batKills.load(std::memory_order_relaxed)),
                    std::to_string(c.otherKills.load(std::memory_order_relaxed))})));
        }
        if (settings.routeMode == 0) {
            ui->text(ui->user, StringView(c.text.Text("settings.maps", "Maps")));
            if (ui->begin_table(ui->user, StringView("global-extermination.maps"), 2,
                    CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0.f, 0.f)) {
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                ui->checkbox(ui->user,
                    StringView(c.text.Text("settings.map100", "Newbud Valley")), &settings.map100);
                ui->table_next_column(ui->user);
                ui->checkbox(ui->user,
                    StringView(c.text.Text("settings.map101", "Ferris City-State")), &settings.map101);
                ui->end_table(ui->user);
            }
        }
        ui->separator(ui->user);
        if (settings.routeMode == 0) {
            if (ui->begin_table(ui->user, StringView("global-extermination.targets"), 3,
                    CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0.f, 0.f)) {
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                ui->checkbox(ui->user,
                    StringView(c.text.Text("settings.ordinary", "Kill ordinary Kibo")),
                    &settings.ordinary);
                ui->table_next_column(ui->user);
                ui->checkbox(ui->user,
                    StringView(c.text.Text("settings.elite", "Kill small chiefs")), &settings.elite);
                ui->table_next_column(ui->user);
                ui->checkbox(ui->user,
                    StringView(c.text.Text("settings.boss", "Kill chiefs")), &settings.boss);
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                ui->checkbox(ui->user,
                    StringView(c.text.Text("settings.weekly", "Kill weekly chiefs")),
                    &settings.weekly);
                ui->end_table(ui->user);
            }
        }
        if (before == settings) return;
        if (before.aoiScan != settings.aoiScan)
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                std::string("setting aoiScan=") + (settings.aoiScan ? "1" : "0") +
                    (settings.aoiScan ? " (AOI centre scan, player stays)" : " (player teleport)"));
        if (before.raritySettle != settings.raritySettle)
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                "setting raritySettle=" + std::to_string(settings.raritySettle));
        {
            std::scoped_lock guard(c.lock);
            c.settings = settings;
        }
        if (!c.config.Queue(Json(settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                c.text.Text("log.save", "Global Extermination settings could not be saved"));
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

CabbirdStatusV1 CABBIRD_CALL CleanupTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api != nullptr) {
            try {
                Runtime runtime(*api, &c.cache);
                if (c.pendingStoryDelegate.load(std::memory_order_acquire) != 0)
                    ProcessSuppressedStory(c, runtime, api);
                RestoreAoiScale(c, runtime);
                if (c.aoiMoved) {
                    const auto player = ReadPlayer(c.player);
                    if (PlayerValid(player))
                        MoveAoi(c, runtime, player.position[0], player.position[1],
                            player.position[2]);
                    c.aoiMoved = false;
                }
                RestorePresenceScan(c, runtime);
            } catch (...) {}
            if (c.hooks != nullptr && c.deathHook.handle.id != 0) {
                static_cast<void>(c.hooks->release(c.hooks->user, c.deathHook.handle));
                c.deathHook = CabbirdUnityMethodHookInfoV1{sizeof(CabbirdUnityMethodHookInfoV1)};
                c.deathHookActive.store(false);
            }
            if (c.hooks != nullptr && c.presenceHook.handle.id != 0) {
                static_cast<void>(c.hooks->release(c.hooks->user, c.presenceHook.handle));
                c.presenceHook = CabbirdUnityMethodHookInfoV1{sizeof(CabbirdUnityMethodHookInfoV1)};
                c.presenceHookActive.store(false);
                c.presenceTargetValid.store(false);
            }
            if (c.hooks != nullptr && c.storyHook.handle.id != 0) {
                static_cast<void>(c.hooks->release(c.hooks->user, c.storyHook.handle));
                c.storyHook = CabbirdUnityMethodHookInfoV1{sizeof(CabbirdUnityMethodHookInfoV1)};
                c.storyHookActive.store(false);
            }
            const auto pending = c.pendingStoryDelegate.exchange(0, std::memory_order_acq_rel);
            if (pending != 0 && api->v1.il2cpp_gchandle_free != nullptr)
                api->v1.il2cpp_gchandle_free(reinterpret_cast<CabbirdIl2CppGCHandleV1>(pending));
            try { c.aura.Stop(*api); }
            catch (const std::exception& error) { ReportError(c, error.what()); }
            catch (...) { ReportError(c, "aura cleanup failed"); }
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.il2cpp != nullptr && c.il2cpp->with_runtime_v2 != nullptr) {
            const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, CleanupTick, &c);
            if (!Succeeded(status)) return status;
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

std::filesystem::path PluginDirectory(Context& c, CabbirdStatusV1& status) {
    std::size_t size{};
    status = c.core->plugin_directory(c.core->user, nullptr, &size);
    if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) return {};
    std::string directory(size, '\0');
    status = c.core->plugin_directory(c.core->user, directory.data(), &size);
    if (!Succeeded(status)) return {};
    while (!directory.empty() && directory.back() == '\0') directory.pop_back();
    return std::filesystem::u8path(directory);
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** out) noexcept {
    if (host == nullptr || out == nullptr) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *out = nullptr;
    try {
        auto context = std::make_unique<Context>(host);
        context->core = Host(host).Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        context->ui = Host(host).Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        context->windows = Host(host).Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        context->il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2).get();
        context->lifecycle = Host(host).Query<CabbirdGameLifecycleServiceV1>(
            CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        context->player = Host(host).Query<CabbirdUnityPlayerServiceV1>(
            CABBIRD_UNITY_PLAYER_SERVICE_V1_ID).get();
        context->teleport = Host(host).Query<CabbirdUnityPlayerTeleportServiceV1>(
            CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID).get();
        context->motion = Host(host).Query<CabbirdUnityPlayerMotionServiceV1>(
            CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID).get();
        context->hooks = Host(host).Query<CabbirdUnityMethodHookServiceV1>(
            CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID).get();
        context->dump = Host(host).Query<CabbirdUnityDumpServiceV1>(
            CABBIRD_UNITY_DUMP_SERVICE_V1_ID).get();
        if (context->core == nullptr || context->core->log == nullptr ||
            context->core->plugin_directory == nullptr || context->ui == nullptr ||
            context->ui->button == nullptr || context->ui->checkbox == nullptr ||
            context->ui->slider_float == nullptr || context->ui->input_uint32 == nullptr ||
            context->ui->separator == nullptr || context->ui->text == nullptr ||
            context->windows == nullptr || context->windows->register_window == nullptr ||
            context->windows->release_window == nullptr || context->windows->begin == nullptr ||
            context->windows->end == nullptr || context->il2cpp == nullptr ||
            context->il2cpp->with_runtime_v2 == nullptr || context->lifecycle == nullptr ||
            context->lifecycle->register_stop_cleanup == nullptr ||
            context->lifecycle->unregister_stop_cleanup == nullptr || context->player == nullptr ||
            context->player->snapshot == nullptr || context->teleport == nullptr ||
            context->teleport->teleport == nullptr || context->teleport->state == nullptr)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = context->config.Bind(host, "global-extermination-settings", Schema());
        if (!Succeeded(status)) return status;
        if (auto saved = context->config.Read()) {
            try {
                const auto loaded = saved->get<Settings>();
                if (Valid(loaded)) {
                    context->settings = loaded;
                    context->settings.aoiScale = static_cast<float>(
                        std::clamp(std::lround(context->settings.aoiScale), 1L, 18L));
                    context->settings.instantKill = 0;
                }
            } catch (...) {}
        }
        const auto ids = LoadProfileIds(host);
        if (ids) {
            try {
                context->aura.Configure({ids->element, ids->formula, 0, 0, 0});
            } catch (const std::exception& error) {
                context->auraError = error.what();
            }
        } else {
            context->auraError = "profile/compatibility.profile.json is unavailable";
        }
        std::vector<std::uint32_t> protectedPets;
        if (ids) protectedPets = ids->protectedPets;
        CabbirdStatusV1 directoryStatus{};
        const auto directory = PluginDirectory(*context, directoryStatus);
        if (directory.empty()) return directoryStatus;
        context->directory = directory;
        context->probeDirectory = "C:\\\\";
        // The profile decides the rarity threshold; without a profile the pet-id
        // list is still the protection, so 0 (disabled) is the safe default.
        const auto rarePetRarity = ids ? ids->rarePetRarity : 0u;
        context->bossTable = LoadBossTable(directory / kBossAsset, protectedPets, rarePetRarity);
        context->points = LoadSpawnPoints(directory / kPointsAsset, context->bossTable);
        if (context->points.empty())
            Log(*context, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                context->text.Text("log.no_points", "The whole-map spawn table is unavailable"));
        const auto cleanup = context->lifecycle->register_stop_cleanup(
            context->lifecycle->user, Cleanup, context.get(), &context->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        if (!context->auraError.empty()) ReportError(*context, context->auraError);
        g_context.store(context.get(), std::memory_order_release);
        *out = context.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto title = c.text.Text("window.title", "Global Extermination");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("global-extermination");
        spec.title = StringView(title);
        spec.initial_width = 480;
        spec.initial_height = 660;
        spec.minimum_width = 100;
        spec.minimum_height = 100;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.running.store(false, std::memory_order_release);
        c.phase = Phase::Idle;
        c.waitUntil = Clock::time_point{};
        c.roundStarted = Clock::time_point{};
        ReleaseHold(c);
        auto result = c.config.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (c.window.id != 0) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else result = status;
        }
        if (c.cleanup.id != 0) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
            else result = status;
        }
        return result;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    g_context.store(nullptr, std::memory_order_release);
    try { delete static_cast<Context*>(raw); } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (descriptor == nullptr || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.global-extermination"), StringView("Global Extermination"),
        StringView("雁低飞"), StringView("0.42.9"), Load, Start, Stop, Unload, Update, Draw};
    return {CABBIRD_STATUS_V1_OK, 0, {}};
}
