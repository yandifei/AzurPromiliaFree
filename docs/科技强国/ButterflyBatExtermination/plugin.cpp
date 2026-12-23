// Butterfly/Bat Extermination Plan - walks every butterfly/bat fixed spawn point, teleports the
// player there, clears the ordinary Kibo standing around that point through the
// game's own damage pipeline, and never kills special Kibo.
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
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

// 小浮蝶 / 浮蝶 / 幻蝶 and 小夜蝠 / 夜蝠 / 影蝠: the butterfly and bat lines.
constexpr std::array<std::int32_t, 6> kTargetPets{500043, 500044, 500045, 500573, 500574, 500575};

constexpr auto kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr auto kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr auto kMonsterList =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr auto kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr auto kCampType = "Lens.Gameplay.Modules.BigWorld.ECampType";
constexpr auto kAliveState = "Lens.Gameplay.Modules.BigWorld.EEntityAliveState";
constexpr auto kSpecialType = "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType";
constexpr auto kRouteAsset = "assets/data/kibo_points.tsv";

struct Settings {
    int allKibo{1};
    float scanInterval{10.f};
    float respawnWait{610.f};
    float killInterval{0.4f};
    int maxHits{24};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, allKibo, scanInterval, respawnWait,
    killInterval, maxHits)

Json Toggle() { return {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}; }
Json Number(double minimum, double maximum) {
    return {{"type", "number"}, {"minimum", minimum}, {"maximum", maximum}};
}
Json Integer(std::uint32_t minimum, std::uint32_t maximum) {
    return {{"type", "integer"}, {"minimum", minimum}, {"maximum", maximum}};
}
Json Schema() {
    Json properties = {
        {"allKibo", Toggle()},
        {"scanInterval", Number(1, 60)},
        {"respawnWait", Number(60, 900)},
        {"killInterval", Number(0.2, 2)},
        {"maxHits", Integer(1, 64)}};
    Json required = Json::array();
    for (const auto& item : properties.items()) required.push_back(item.key());
    return {{"type", "object"},
            {"properties", std::move(properties)},
            {"required", std::move(required)},
            {"additionalProperties", false}};
}
bool Valid(const Settings& s) {
    return (s.allKibo == 0 || s.allKibo == 1) && std::isfinite(s.scanInterval) &&
        s.scanInterval >= 1.f && s.scanInterval <= 60.f && std::isfinite(s.respawnWait) &&
        s.respawnWait >= 60.f && s.respawnWait <= 900.f && std::isfinite(s.killInterval) &&
        s.killInterval >= 0.2f && s.killInterval <= 2.f && s.maxHits >= 1 && s.maxHits <= 64;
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
    static constexpr std::uint32_t kSchemaVersion = 2;
    const CabbirdConfigServiceV1* config_{};
    std::string id_;
    ConfigSaveQueue queue_;
};

struct ProfileIds {
    std::uint32_t element{}, formula{}, rarePetRarity{};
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

struct Point {
    int scene{};
    int petId{};
    double x{}, y{}, z{};
};

bool IsTargetSpecies(std::int32_t petId) {
    return std::find(kTargetPets.begin(), kTargetPets.end(), petId) != kTargetPets.end();
}

// assets/data/kibo_points.tsv: scene, kind, x, y, z, petId, family, elements, zh, ja, line.
std::vector<Point> LoadPoints(const std::filesystem::path& file) {
    std::vector<Point> points;
    std::ifstream input(file, std::ios::binary);
    if (!input) return points;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::array<std::string, 11> cells{};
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
        const double x = std::strtod(cells[2].c_str(), nullptr);
        const double y = std::strtod(cells[3].c_str(), nullptr);
        const double z = std::strtod(cells[4].c_str(), nullptr);
        const int petId = static_cast<int>(std::strtol(cells[5].c_str(), nullptr, 10));
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
        if (cells[1] != "f") continue;
        if (!IsTargetSpecies(petId)) continue;
        points.push_back(Point{scene, petId, x, y, z});
    }
    // The same spawn group can list several butterfly members on one spot, and a
    // point may appear under more than one species. Teleport once per spot.
    std::vector<Point> unique;
    unique.reserve(points.size());
    for (const auto& point : points) {
        const bool duplicate = std::any_of(unique.begin(), unique.end(), [&](const Point& other) {
            return other.scene == point.scene && std::fabs(other.x - point.x) < 0.001 &&
                std::fabs(other.y - point.y) < 0.001 && std::fabs(other.z - point.z) < 0.001;
        });
        if (!duplicate) unique.push_back(point);
    }
    return unique;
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

// ---- Game-domain entity reader -------------------------------------------------

using Runtime = native::Runtime;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Class = CabbirdIl2CppClassV1;

struct EntityInfo {
    std::int32_t id{}, version{};
    std::uint32_t index{};
    std::uint64_t uuid{};
    std::int32_t petId{};
    std::int32_t entityType{}, camp{};
    std::int32_t special{};
    bool flash{};
    std::int32_t colorful{};
    double x{}, y{}, z{};
    bool variant{};
    bool alive{};
};

class Access final {
public:
    explicit Access(Runtime& runtime) : r_(runtime) {
        std::size_t index{};
        for (const char* name : {"Monster", "KiBoMonster", "KiBoBoss"})
            kinds_[index++] = r_.Enum(kEntityType, name);
        camps_[0] = r_.Enum(kCampType, "Monster");
        camps_[1] = r_.Enum(kCampType, "Monster2");
        alive_ = r_.Enum(kAliveState, "Alive");
        index = 0;
        for (const char* name : {"Color", "Flash", "FlashAndColor", "Colorful", "FlashAndColorful"})
            rare_[index++] = r_.Enum(kSpecialType, name);
    }

    std::vector<EntityInfo> Monsters(std::size_t limit = 2048) {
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
    bool HostileCamp(std::int32_t camp) const {
        return std::find(camps_.begin(), camps_.end(), camp) != camps_.end();
    }
    struct HpSample {
        bool ok{};
        double hp{};
        double total{};
    };
    HpSample ReadHp(std::int32_t id) {
        HpSample sample;
        try {
            auto* data = Data(Lookup(id));
            if (data == nullptr) return sample;
            auto* property = r_.Invoke(r_.Method(ClassOf(data), "get_aliveProperty",
                "Lens.Gameplay.Modules.BigWorld.AliveProperty"), data);
            if (property == nullptr) return sample;
            sample.hp = FloatProperty(property, "hp");
            sample.total = FloatProperty(property, "TotalHp");
            sample.ok = true;
        } catch (...) { sample.ok = false; }
        return sample;
    }

private:
    Object* Lookup(std::int32_t id) {
        return r_.Invoke(r_.Method(kManager, "GetEntity", kHandle, {"System.Int32"}, true), nullptr, {&id});
    }
    double FloatProperty(Object* owner, const char* name) {
        std::string type;
        const auto* method = OptionalGetter(owner, name, type);
        native::Require(method != nullptr, "HP property is unavailable");
        auto* boxed = r_.Invoke(method, owner);
        if (type == "System.Single") return r_.Value<float>(boxed);
        native::Require(type == "Lens.Gameplay.Modules.BigWorld.MyFloat", "HP value type mismatch");
        return r_.Value<float>(r_.Invoke(r_.Method("Lens.Gameplay.Utility.MyFloatUtility", "GetFloat",
            "System.Single", {type}, true), nullptr, {r_.Payload(boxed)}));
    }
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
        out.alive = Value<std::int32_t>(data, "aliveState", kAliveState) == alive_;
        out.petId = PetId(data);
        out.special = OptionalInt(data, "SpecialTypeParam");
        out.flash = OptionalBool(data, "IsFlash");
        out.colorful = OptionalInt(data, "ColorfulId");
        out.variant = out.flash || out.colorful > 0 ||
            std::any_of(rare_.begin(), rare_.end(),
                [&](std::int32_t value) { return value == out.special; });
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

    Runtime& r_;
    std::array<std::int32_t, 3> kinds_{};
    std::array<std::int32_t, 2> camps_{};
    std::array<std::int32_t, 5> rare_{};
    std::int32_t alive_{};
};

// ---- Plugin context ------------------------------------------------------------

enum class Phase { Idle, Scan, Travel, Settle, Kill, Sleep };

struct TravelState {
    bool active{};
    std::uint64_t entity{};
    std::uint32_t baseline{};
    double target[3]{};
    Clock::time_point deadline{};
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
    CabbirdGenerationHandleV1 window{}, cleanup{}, hold{};

    std::mutex lock;
    Settings settings;
    std::atomic_bool running{};

    // Render/Draw never touches the game-thread fields above. The game thread
    // publishes a copy here and the UI sends one of these commands back.
    struct UiSnapshot {
        Phase phase{Phase::Idle};
        std::size_t cursor{};
        std::size_t routeSize{};
        std::size_t cooling{};
        std::uint64_t pointsDone{};
        int lastEntities{};
        int lastButterflies{};
        int lastTargets{};
        std::string current;
        Clock::time_point nextScan{};
    };
    std::mutex uiLock;
    UiSnapshot uiSnapshot;
    std::atomic<int> uiCommand{0}; // 1 = start, 2 = stop

    std::vector<Point> points;
    std::vector<std::size_t> route;
    std::vector<Clock::time_point> cooldown;
    std::size_t cursor{};
    std::size_t cooling{};
    Phase phase{Phase::Idle};
    Clock::time_point nextScan{}, settleDeadline{}, settleAt{}, nextKill{}, lastScanAt{};
    TravelState travel;
    int killRounds{};
    std::atomic<std::uint64_t> kills{};
    std::uint64_t pointsDone{};
    std::string current;
    std::vector<EntityInfo> lastCandidates;
    int lastEntities{};
    int lastButterflies{};
    int lastTargets{};
    std::set<std::int32_t> protectedPets;
    std::string auraError;
    std::string lastError;
    bool probeDone{};
    Clock::time_point nextStrikeLog{};
    native::Cache cache;
    native_aura::Aura aura;
};

void Log(Context& c, std::uint32_t level, const std::string& message) {
    if (c.core != nullptr && c.core->log != nullptr)
        c.core->log(c.core->user, level, StringView(message));
}
void ReportError(Context& c, const std::string& error) {
    if (error == c.lastError) return;
    c.lastError = error;
    if (error.empty()) return;
    const std::string_view args[]{error};
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        c.text.Format("log.error", "Butterfly/Bat Extermination Plan failed: {0}", args));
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

// Game thread: publish the fields the UI renders.
void PublishUi(Context& c) {
    Context::UiSnapshot snapshot;
    snapshot.phase = c.phase;
    snapshot.cursor = c.cursor;
    snapshot.routeSize = c.route.size();
    snapshot.cooling = c.cooling;
    snapshot.pointsDone = c.pointsDone;
    snapshot.lastEntities = c.lastEntities;
    snapshot.lastButterflies = c.lastButterflies;
    snapshot.lastTargets = c.lastTargets;
    snapshot.current = c.current;
    snapshot.nextScan = c.nextScan;
    std::scoped_lock guard(c.uiLock);
    c.uiSnapshot = std::move(snapshot);
}

// Game thread: apply a start/stop request posted by Draw.
void ApplyUiCommand(Context& c) {
    const int command = c.uiCommand.exchange(0, std::memory_order_acq_rel);
    if (command == 1) {
        c.running.store(true, std::memory_order_release);
        c.phase = Phase::Scan;
        c.lastError.clear();
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            c.text.Text("log.started", "Loop started"));
    } else if (command == 2) {
        c.running.store(false, std::memory_order_release);
        c.phase = Phase::Idle;
        c.travel.active = false;
        ReleaseHold(c);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            c.text.Text("log.stopped", "Loop stopped"));
    }
}

double SquaredDistance(const CabbirdUnityPlayerSnapshotV1& player, const EntityInfo& info) {
    const double dx = player.position[0] - info.x;
    const double dy = player.position[1] - info.y;
    const double dz = player.position[2] - info.z;
    return dx * dx + dy * dy + dz * dz;
}

bool Wanted(Access& access, const EntityInfo& info, const Settings& s,
            const std::set<std::int32_t>& protectedPets) {
    if (info.petId <= 0) return false;
    if (!info.alive) return false;
    if (protectedPets.count(info.petId) != 0) return false;
    if (info.variant) return false;
    if (!IsTargetSpecies(info.petId)) {
        if (s.allKibo == 0) return false;
        if (!access.MonsterKind(info.entityType)) return false;
        if (!access.HostileCamp(info.camp)) return false;
    }
    return true;
}

bool ButterflyPresent(Access& access) {
    for (const auto& info : access.Monsters()) {
        if (info.petId > 0 && IsTargetSpecies(info.petId) && !info.variant && info.alive)
            return true;
    }
    return false;
}

void StartNextPoint(Context& c, const Settings& s, const CabbirdUnityPlayerSnapshotV1& player,
                    Clock::time_point now);

bool BeginTravel(Context& c, const Point& point, const CabbirdUnityPlayerSnapshotV1& player,
                 Clock::time_point now) {
    if (c.teleport == nullptr || c.teleport->teleport == nullptr) return false;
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
    c.travel.target[0] = point.x;
    c.travel.target[1] = point.y + 0.6;
    c.travel.target[2] = point.z;
    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
    request.entity_id = player.entity_id;
    request.position[0] = c.travel.target[0];
    request.position[1] = c.travel.target[1];
    request.position[2] = c.travel.target[2];
    const auto status = c.teleport->teleport(c.teleport->user, &request);
    if (!Succeeded(status)) {
        const std::string code = std::to_string(status.code);
        const std::string_view args[]{code};
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            c.text.Format("log.teleport_failed", "Teleport rejected: {0}", args));
        return false;
    }
    c.travel.active = true;
    c.travel.deadline = now + std::chrono::seconds(6);
    c.current = "scene " + std::to_string(point.scene) + " / pet " + std::to_string(point.petId);
    return true;
}

// 0 = pending, 1 = arrived, -1 = failed.
int PollTravel(Context& c, Clock::time_point now) {
    CabbirdUnityPlayerWriteResultV1 state{sizeof(state)};
    // The game adjusts the landing point (ground snap, server correction), so
    // the result code decides arrival, not an exact applied_position match.
    if (c.teleport != nullptr && c.teleport->state != nullptr &&
        Succeeded(c.teleport->state(c.teleport->user, &state)) &&
        state.request_sequence != c.travel.baseline && state.entity_id == c.travel.entity) {
        if (state.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) return 1;
        if (state.result_code > CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) return -1;
    }
    if (now >= c.travel.deadline) return -1;
    return 0;
}

void StartNextPoint(Context& c, const Settings& s, const CabbirdUnityPlayerSnapshotV1& player,
                    Clock::time_point now) {
    while (c.cursor < c.route.size()) {
        const auto index = c.route[c.cursor];
        if (index < c.cooldown.size() && now < c.cooldown[index]) {
            ++c.cursor;
            continue;
        }
        if (!BeginTravel(c, c.points[index], player, now)) {
            if (index < c.cooldown.size())
                c.cooldown[index] = now + std::chrono::seconds(120);
            ++c.cursor;
            continue;
        }
        c.phase = Phase::Travel;
        return;
    }
    c.travel.active = false;
    c.cooling = 0;
    for (const auto& until : c.cooldown)
        if (now < until) ++c.cooling;
    c.phase = Phase::Sleep;
    c.nextScan = now + std::chrono::milliseconds(static_cast<int>(s.scanInterval * 1000.f));
}

void StartScan(Context& c, const Settings& s, const CabbirdUnityPlayerSnapshotV1& player,
               Clock::time_point now) {
    std::vector<std::pair<double, std::size_t>> order;
    order.reserve(c.points.size());
    for (std::size_t index = 0; index < c.points.size(); ++index) {
        if (index < c.cooldown.size() && now < c.cooldown[index]) continue;
        const auto& point = c.points[index];
        const double dx = player.position[0] - point.x;
        const double dy = player.position[1] - point.y;
        const double dz = player.position[2] - point.z;
        order.emplace_back(dx * dx + dy * dy + dz * dz, index);
    }
    std::sort(order.begin(), order.end());
    c.route.clear();
    for (const auto& item : order) c.route.push_back(item.second);
    c.cursor = 0;
    c.travel.active = false;
    StartNextPoint(c, s, player, now);
}

void TickTravel(Context& c, const Settings& s, const CabbirdUnityPlayerSnapshotV1& player,
                Clock::time_point now) {
    if (!c.travel.active) {
        StartNextPoint(c, s, player, now);
        return;
    }
    const int poll = PollTravel(c, now);
    if (poll == 0) return;
    ReleaseHold(c);
    const auto index = c.route[c.cursor];
    if (poll == 1) {
        c.phase = Phase::Settle;
        c.settleAt = now + std::chrono::milliseconds(300);
        c.settleDeadline = now + std::chrono::milliseconds(2500);
        c.killRounds = 0;
        return;
    }
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        c.text.Text("log.travel_failed", "Teleport confirmation failed"));
    if (index < c.cooldown.size())
        c.cooldown[index] = now + std::chrono::seconds(120);
    ++c.cursor;
    StartNextPoint(c, s, player, now);
}

void TickSettle(Context& c, Runtime& runtime, const Settings& s,
                const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    if (now < c.settleAt) return;
    if (now - c.lastScanAt < std::chrono::milliseconds(250)) return;
    c.lastScanAt = now;
    Access access(runtime);
    const bool present = ButterflyPresent(access);
    if (present) {
        c.phase = Phase::Kill;
        c.nextKill = now;
        c.killRounds = 0;
        return;
    }
    if (now < c.settleDeadline) return;
    const auto index = c.route[c.cursor];
    if (index < c.cooldown.size())
        c.cooldown[index] = now +
            std::chrono::milliseconds(static_cast<int>(s.respawnWait * 1000.f));
    ++c.cursor;
    StartNextPoint(c, s, player, now);
}

void TickKill(Context& c, const CabbirdIl2CppApiV2& api, Runtime& runtime, const Settings& s,
              const CabbirdUnityPlayerSnapshotV1& player, Clock::time_point now) {
    if (now < c.nextKill) return;
    c.nextKill = now + std::chrono::milliseconds(static_cast<int>(s.killInterval * 1000.f));
    Access access(runtime);
    const auto infos = access.Monsters();
    std::vector<std::pair<double, std::int32_t>> targets;
    bool butterflyAlive = false;
    c.lastCandidates.clear();
    c.lastEntities = static_cast<int>(infos.size());
    int butterflies{};
    for (const auto& info : infos) {
        if (info.petId > 0 && IsTargetSpecies(info.petId) && !info.variant && info.alive) {
            butterflyAlive = true;
            ++butterflies;
        }
        if (!Wanted(access, info, s, c.protectedPets)) continue;
        targets.emplace_back(SquaredDistance(player, info), info.id);
        if (c.lastCandidates.size() < 24) c.lastCandidates.push_back(info);
    }
    c.lastButterflies = butterflies;
    c.lastTargets = static_cast<int>(targets.size());
    if (targets.empty()) {
        const auto index = c.route[c.cursor];
        // A cleared point must enter the respawn cooldown, otherwise the next
        // scan immediately revisits every point that was just cleared.
        if (index < c.cooldown.size())
            c.cooldown[index] = now +
                std::chrono::milliseconds(static_cast<int>(s.respawnWait * 1000.f));
        if (!butterflyAlive) {
            ++c.pointsDone;
            const std::string killsText = std::to_string(c.kills.load(std::memory_order_relaxed));
            const std::string_view args[]{killsText};
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                c.text.Format("log.point_done", "Point cleared, {0} kills so far", args));
        }
        ++c.cursor;
        StartNextPoint(c, s, player, now);
        return;
    }
    // Every valid loaded entity is removed; a pass is only chunked so a single
    // Strike call never takes an unbounded list.
    std::sort(targets.begin(), targets.end());
    constexpr std::size_t kChunk = 16;
    if (targets.size() > kChunk) targets.resize(kChunk);
    std::vector<std::int32_t> ids;
    ids.reserve(targets.size());
    for (const auto& target : targets) ids.push_back(target.second);
    const int firstId = ids.front();
    const auto before = access.ReadHp(firstId);
    const auto result = c.aura.Strike(api, ids, static_cast<std::uint32_t>(s.maxHits));
    c.kills.fetch_add(result.kills, std::memory_order_relaxed);
    if (!result.error.empty()) ReportError(c, result.error);
    if ((result.hits == 0 || result.kills == 0) && now >= c.nextStrikeLog) {
        c.nextStrikeLog = now + std::chrono::seconds(5);
        const auto after = access.ReadHp(firstId);
        const std::string targetsText = std::to_string(ids.size());
        const std::string hitsText = std::to_string(result.hits);
        const std::string killsText = std::to_string(result.kills);
        const std::string estimateText = std::to_string(result.estimate);
        const std::string beforeText = before.ok ? std::to_string(before.hp) : std::string("?");
        const std::string afterText = after.ok ? std::to_string(after.hp) : std::string("?");
        const std::string totalText = before.ok ? std::to_string(before.total) : std::string("?");
        const std::string_view args[]{targetsText, hitsText, killsText, beforeText, afterText,
            totalText, estimateText};
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            c.text.Format("log.strike_diag",
                "Strike diagnostic: targets {0}, hits {1}, kills {2}, hp {3} -> {4} / {5}, estimate {6}",
                args));
    }
    ++c.killRounds;
    if (c.killRounds >= 30) {
        const auto index = c.route[c.cursor];
        if (index < c.cooldown.size())
            c.cooldown[index] = now +
                std::chrono::milliseconds(static_cast<int>(s.respawnWait * 1000.f));
        ++c.cursor;
        StartNextPoint(c, s, player, now);
    }
}

// One-shot read-only check of the damage pipeline pieces. A missing element /
// formula / verify shape used to fail silently (Strike returns no hits), so the
// state is logged once per plugin generation.
void ProbeDamage(Context& c, Runtime& r) {
    const auto report = [&](std::string_view label, bool ok, std::string_view detail) {
        std::string message = "damage probe " + std::string(label) + (ok ? ": ok" : ": FAIL");
        if (!detail.empty()) { message += " ("; message += detail; message += ")"; }
        Log(c, ok ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING, message);
    };
    const auto run = [&](std::string_view label, auto&& body) {
        try {
            const std::string detail = body();
            report(label, true, detail);
        } catch (const std::exception& error) { report(label, false, error.what()); }
        catch (...) { report(label, false, "unknown error"); }
    };
    run("Player snapshot", [&]() -> std::string {
        CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
        const auto status = c.player->snapshot(c.player->user, &snapshot);
        if (!Succeeded(status)) return "status=" + std::to_string(status.code);
        std::string detail = "flags=" + std::to_string(snapshot.flags) +
            " entity=" + std::to_string(snapshot.entity_id) +
            " pos=(" + std::to_string(snapshot.position[0]) + "," +
            std::to_string(snapshot.position[1]) + "," + std::to_string(snapshot.position[2]) + ")";
        if (snapshot.reason[0] != '\0') detail += " reason=" + std::string(snapshot.reason);
        return detail;
    });
    run("EntityManager.GetAllMonsters", [&]() -> std::string {
        Access access(r);
        return "count=" + std::to_string(access.Monsters().size());
    });
    run("SkillConfigManager.GetElement(705283724)", [&]() -> std::string {
        const auto* get = r.TryMethod("Lens.Gameplay.Modules.BigWorld.SkillConfigManager", "GetElement",
            "Azur.Core.MMap.ConfigObject", {"System.Int32"}, true);
        if (get == nullptr) return "method shape missing";
        std::int32_t id = 705283724;
        auto* config = r.Invoke(get, nullptr, {&id});
        if (config == nullptr) return "returned null";
        auto* cls = r.Api().v1.il2cpp_object_get_class(config);
        bool valid{};
        if (const auto* isValid = r.TryMethod(cls, "get_isValid", "System.Boolean"))
            valid = r.Value<bool>(r.Invoke(isValid, config));
        return "class=" + r.View().TypeName(r.Api().v1.il2cpp_class_get_type(cls)) +
            " isValid=" + (valid ? "true" : "false");
    });
    run("BattleConfigManager formula 104", [&]() -> std::string {
        auto* data = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.BattleConfigManager",
            "get_elementFormulaConfig", "Lens.Gameplay.Modules.BigWorld.Config.ElementFormulaData", {}, true));
        if (data == nullptr) return "formula data null";
        std::int32_t id = 104;
        auto* formula = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.Config.ElementFormulaData", "GetId",
            "Lens.Gameplay.Modules.BigWorld.Config.TElement_formula", {"System.Int32"}), data, {&id});
        return formula == nullptr ? "GetId(104) returned null" : std::string{};
    });
    run("Protocal.Cs.SkillVerifyTypeNone", [&]() -> std::string {
        return "value=" + std::to_string(r.Enum("Protocal.Cs.SkillVerifyType", "SkillVerifyTypeNone"));
    });
    run("DamageElement.Parse", [&]() -> std::string {
        auto* cls = r.Class("Lens.Gameplay.Modules.BigWorld.DamageElement");
        const auto* three = r.TryMethod(cls, "Parse", "System.Void",
            {"Azur.Core.MMap.ConfigObject", "Lens.Gameplay.Modules.BigWorld.SkillSourceStruct", "CustomBattleVerifyInfo"});
        const auto* four = r.TryMethod(cls, "Parse", "System.Void",
            {"Azur.Core.MMap.ConfigObject", "System.Int32", "System.UInt64", "CustomBattleVerifyInfo"});
        if (three == nullptr && four == nullptr) return "no matching Parse overload";
        return std::string("3arg=") + (three ? "yes" : "no") + " 4arg=" + (four ? "yes" : "no");
    });
    run("DamageElement.SetExecutor", [&]() -> std::string {
        auto* cls = r.Class("Lens.Gameplay.Modules.BigWorld.DamageElement");
        return r.TryMethod(cls, "SetExecutor", "System.Void", {kHandle, kHandle, kHandle, kHandle})
            ? std::string{} : std::string("missing");
    });
    run("Entity.Execute", [&]() -> std::string {
        auto* cls = r.Class("Lens.Gameplay.Modules.BigWorld.Entity");
        return r.TryMethod(cls, "Execute", "System.Void", {"Lens.Gameplay.Modules.BigWorld.IElement"})
            ? std::string{} : std::string("missing");
    });
    run("CustomBattleVerifyInfo fields", [&]() -> std::string {
        auto* cls = r.Class("CustomBattleVerifyInfo");
        const auto* kind = r.TryField(cls, "skillVerifyType", "Protocal.Cs.SkillVerifyType");
        const auto* time = r.TryField(cls, "opTime", "System.UInt64");
        if (kind == nullptr || time == nullptr)
            return std::string("skillVerifyType=") + (kind ? "yes" : "no") +
                " opTime=" + (time ? "yes" : "no");
        return {};
    });
    run("FormulaUtility.Calculate", [&]() -> std::string {
        const auto* method = r.TryMethod("Lens.Gameplay.Modules.BigWorld.FormulaUtility", "Calculate",
            "System.Single", {"Lens.Gameplay.Modules.BigWorld.Config.TElement_formula",
                "Lens.Gameplay.Modules.BigWorld.IElement", "System.Collections.Generic.List<System.Int32>",
                "Lens.Gameplay.Modules.BigWorld.AliveData", "Lens.Gameplay.Modules.BigWorld.AliveData",
                "Lens.Gameplay.Modules.BigWorld.AliveData"}, true);
        return method ? std::string{} : std::string("method shape missing");
    });
    run("SkillSourceStruct.s_default", [&]() -> std::string {
        return r.TryField("Lens.Gameplay.Modules.BigWorld.SkillSourceStruct", "s_default",
                   "Lens.Gameplay.Modules.BigWorld.SkillSourceStruct", true)
            ? std::string{} : std::string("missing");
    });
    run("AddElementStruct.DEFAULT.collisionInfo", [&]() -> std::string {
        auto* cls = r.Class("Lens.Gameplay.Modules.BigWorld.AddElementStruct");
        if (cls == nullptr) return "class missing";
        return r.TryField(cls, "collisionInfo", "Lens.Gameplay.Modules.BigWorld.CollisionInfo")
            ? std::string{} : std::string("missing");
    });
    run("ClassManager.Get", [&]() -> std::string {
        return r.TryMethod("Lens.Framework.ClassManager", "Get", "Lens.Framework.IClass",
                   {"System.Type"}, true)
            ? std::string{} : std::string("missing");
    });
    for (const char* className : {
             "Lens.Gameplay.Modules.BigWorld.DamageElement",
             "Lens.Gameplay.Modules.BigWorld.Entity",
             "Lens.Gameplay.Modules.BigWorld.AliveProperty",
             "Lens.Gameplay.Modules.BigWorld.SkillConfigManager",
             "Lens.Gameplay.Modules.BigWorld.FormulaUtility",
             "Lens.Gameplay.Modules.BigWorld.EntityUtility",
             "CustomBattleVerifyInfo"}) {
        run(std::string("methods ") + className, [&]() -> std::string {
            auto* cls = r.Class(className);
            std::string list;
            std::size_t count{};
            void* iterator{};
            while (const auto* method = r.Api().v1.il2cpp_class_get_methods(cls, &iterator)) {
                const char* name = r.Api().v1.il2cpp_method_get_name(method);
                if (name == nullptr) continue;
                if (list.size() < 3000) {
                    list += name;
                    list += "/";
                    list += std::to_string(r.Api().v1.il2cpp_method_get_param_count(method));
                    list += " ";
                }
                if (++count > 300) break;
            }
            return "n=" + std::to_string(count) + " " + list;
        });
    }
}

CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api == nullptr || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!c.probeDone) {
            c.probeDone = true;
            Runtime runtime(*api, &c.cache);
            ProbeDamage(c, runtime);
        }
        ApplyUiCommand(c);
        struct Publish {
            Context& c;
            ~Publish() { PublishUi(c); }
        } publish{c};
        if (!c.running.load(std::memory_order_acquire)) return Ok();
        if (!c.auraError.empty()) {
            ReportError(c, c.auraError);
            c.running.store(false, std::memory_order_release);
            return Ok();
        }
        if (c.points.empty()) {
            ReportError(c, "assets/data/kibo_points.tsv has no butterfly point");
            c.running.store(false, std::memory_order_release);
            return Ok();
        }
        Settings settings;
        { std::scoped_lock guard(c.lock); settings = c.settings; }
        const auto player = ReadPlayer(c.player);
        if (!PlayerValid(player)) {
            ReportError(c, "controlling hero is unavailable");
            return Ok();
        }
        Runtime runtime(*api, &c.cache);
        const auto now = Clock::now();
        switch (c.phase) {
            case Phase::Idle:
            case Phase::Scan: StartScan(c, settings, player, now); break;
            case Phase::Travel: TickTravel(c, settings, player, now); break;
            case Phase::Settle: TickSettle(c, runtime, settings, player, now); break;
            case Phase::Kill: TickKill(c, *api, runtime, settings, player, now); break;
            case Phase::Sleep:
                if (now >= c.nextScan) StartScan(c, settings, player, now);
                break;
        }
        return Ok();
    } catch (const std::exception& error) {
        ReportError(c, error.what());
        c.phase = Phase::Sleep;
        c.nextScan = Clock::now() + std::chrono::seconds(3);
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        ReportError(c, "game tick failed");
        c.phase = Phase::Sleep;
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

// ---- UI ------------------------------------------------------------------------

std::string PhaseName(Context& c, Phase phase) {
    switch (phase) {
        case Phase::Idle: return c.text.Text("phase.idle", "Idle");
        case Phase::Scan: return c.text.Text("phase.scan", "Scanning");
        case Phase::Travel: return c.text.Text("phase.travel", "Traveling");
        case Phase::Settle: return c.text.Text("phase.settle", "Waiting for spawn");
        case Phase::Kill: return c.text.Text("phase.kill", "Clearing");
        case Phase::Sleep: return c.text.Text("phase.sleep", "Waiting to rescan");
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
        Context::UiSnapshot snapshot;
        {
            std::scoped_lock guard(c.lock);
            settings = c.settings;
        }
        {
            std::scoped_lock guard(c.uiLock);
            snapshot = c.uiSnapshot;
        }
        const Settings before = settings;
        const bool running = c.running.load(std::memory_order_acquire);
        const std::string toggle = running
            ? c.text.Text("button.stop", "Stop")
            : c.text.Text("button.start", "Start");
        if (ui->button(ui->user, StringView(toggle), 0, 0) != 0)
            c.uiCommand.store(running ? 2 : 1, std::memory_order_release);
        ui->separator(ui->user);
        const std::string phase = PhaseName(c, snapshot.phase);
        const std::string cursor = std::to_string(snapshot.routeSize == 0 ? 0 : snapshot.cursor + 1);
        const std::string total = std::to_string(snapshot.routeSize);
        const std::string cooling = std::to_string(snapshot.cooling);
        const std::string done = std::to_string(static_cast<unsigned long long>(snapshot.pointsDone));
        const std::string kills = std::to_string(c.kills.load(std::memory_order_relaxed));
        {
            const std::string_view args[]{phase};
            ui->text(ui->user, StringView(c.text.Format("status.phase", "Phase: {0}", args)));
        }
        {
            const std::string_view args[]{cursor, total, done};
            ui->text(ui->user, StringView(c.text.Format("status.route",
                "Point {0}/{1} | cleared {2}", args)));
        }
        {
            const std::string_view args[]{kills};
            ui->text(ui->user, StringView(c.text.Format("status.kills", "Kills: {0}", args)));
        }
        {
            const std::string entities = std::to_string(snapshot.lastEntities);
            const std::string butterflies = std::to_string(snapshot.lastButterflies);
            const std::string targets = std::to_string(snapshot.lastTargets);
            const std::string_view args[]{entities, butterflies, targets};
            ui->text(ui->user, StringView(c.text.Format("status.scan",
                "Last scan: {0} entities, {1} butterflies/bats, {2} targets", args)));
        }
        if (!snapshot.current.empty()) ui->text(ui->user, StringView(snapshot.current));
        if (snapshot.phase == Phase::Sleep) {
            const auto wait = std::chrono::duration_cast<std::chrono::seconds>(snapshot.nextScan - Clock::now());
            const std::string seconds = std::to_string(std::max<long long>(0, wait.count()));
            const std::string_view args[]{seconds, cooling};
            ui->text(ui->user, StringView(c.text.Format("status.next",
                "Rescan in {0} s | {1} points cooling", args)));
        }
        ui->separator(ui->user);
        ui->checkbox(ui->user,
            StringView(c.text.Text("settings.all_kibo", "Kill every ordinary Kibo in range")),
            &settings.allKibo);
        ui->slider_float(ui->user,
            StringView(c.text.Text("settings.scan_interval", "Rescan interval (s)")),
            &settings.scanInterval, 1.f, 60.f);
        ui->slider_float(ui->user,
            StringView(c.text.Text("settings.respawn_wait", "Respawn wait (s)")),
            &settings.respawnWait, 60.f, 900.f);
        ui->slider_float(ui->user,
            StringView(c.text.Text("settings.kill_interval", "Kill pass interval (s)")),
            &settings.killInterval, 0.2f, 2.f);
        std::uint32_t maxHits = static_cast<std::uint32_t>(settings.maxHits);
        ui->input_uint32(ui->user,
            StringView(c.text.Text("settings.max_hits", "Hits per target")), &maxHits, 1, 8);
        settings.maxHits = static_cast<int>(std::clamp<std::uint32_t>(maxHits, 1, 64));
        if (before == settings) return;
        {
            std::scoped_lock guard(c.lock);
            c.settings = settings;
        }
        if (!c.config.Queue(Json(settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                c.text.Text("log.save", "Butterfly/Bat Extermination Plan settings could not be saved"));
    } catch (...) {}
}

// ---- Lifecycle -----------------------------------------------------------------

CabbirdStatusV1 CABBIRD_CALL CleanupTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api != nullptr) {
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
        const auto status = context->config.Bind(host, "butterfly-loop-settings", Schema());
        if (!Succeeded(status)) return status;
        if (auto saved = context->config.Read()) {
            try {
                const auto loaded = saved->get<Settings>();
                if (Valid(loaded)) context->settings = loaded;
            } catch (...) {}
        }
        if (const auto ids = LoadProfileIds(host)) {
            try {
                context->aura.Configure({ids->element, ids->formula, 0, 0, ids->rarePetRarity});
            } catch (const std::exception& error) {
                context->auraError = error.what();
            }
            for (const auto pet : ids->protectedPets)
                context->protectedPets.insert(static_cast<std::int32_t>(pet));
        } else {
            context->auraError = "profile/compatibility.profile.json is unavailable";
        }
        // Special species stay excluded even when the profile is missing them.
        context->protectedPets.insert(500220);
        context->protectedPets.insert(500313);
        std::size_t size{};
        auto directoryStatus = context->core->plugin_directory(context->core->user, nullptr, &size);
        if (!Succeeded(directoryStatus) && directoryStatus.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL)
            return directoryStatus;
        std::string directory(size, '\0');
        directoryStatus = context->core->plugin_directory(context->core->user, directory.data(), &size);
        if (!Succeeded(directoryStatus)) return directoryStatus;
        while (!directory.empty() && directory.back() == '\0') directory.pop_back();
        const std::u8string directoryUtf8(reinterpret_cast<const char8_t*>(directory.data()),
            directory.size());
        context->points = LoadPoints(std::filesystem::path(directoryUtf8) / kRouteAsset);
        context->cooldown.assign(context->points.size(), Clock::time_point{});
        if (context->points.empty())
            Log(*context, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                context->text.Text("log.no_points", "Butterfly point data is unavailable"));
        const auto cleanup = context->lifecycle->register_stop_cleanup(
            context->lifecycle->user, Cleanup, context.get(), &context->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        if (!context->auraError.empty()) ReportError(*context, context->auraError);
        *out = context.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto title = c.text.Text("window.title", "Butterfly/Bat Extermination Plan");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("butterfly-loop");
        spec.title = StringView(title);
        spec.initial_width = 460;
        spec.initial_height = 430;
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
    try { delete static_cast<Context*>(raw); } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (descriptor == nullptr || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("research.butterfly-loop"), StringView("Butterfly/Bat Extermination Plan"),
        StringView("yandifei"), StringView("0.1.8"), Load, Start, Stop, Unload, Update,
        Draw};
    return {CABBIRD_STATUS_V1_OK, 0, {}};
}













