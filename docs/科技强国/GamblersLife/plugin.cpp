// Gambler's Life - clears ordinary Kibo in range and keeps shiny / variant
// Kibo one strike away from death so they can be captured instead of lost.
//
// The damage path (EntityManager.GetAllMonsters + DamageElement + Entity.Execute)
// is the same one CombatTools' kill aura uses; it is the game's own battle
// pipeline, not an entity delete. The aura helpers are vendored from the
// Cabbird plugin_support headers (upstream commit 16cf426) and only depend on
// the public CabbirdSDK.

#include "vendor/native_aura.hpp"

#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/json.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/profile.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/ui_resources.h"
#include "cabbird/sdk/services/unity.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

constexpr auto kAuraContract = "research.gamblers-life.aura.v1";

struct Settings {
    int enabled{1}, captureNoCooldown{1}, keepRare{1}, includeBoss{}, avoidMimics{1}, mapScan{1};
    int apiProbe{}, refreshProbe{}, hudProbe{}, nativeProbe{1};
    float interval{1.f};
    // HP floor kept on protected targets, in percent of their maximum HP.
    float keepPercent{1.f};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, enabled, captureNoCooldown, keepRare,
    includeBoss, avoidMimics, mapScan, apiProbe, refreshProbe, hudProbe, nativeProbe, interval, keepPercent)

Json Toggle() { return {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}; }
Json Number(double minimum, double maximum) {
    return {{"type", "number"}, {"minimum", minimum}, {"maximum", maximum}};
}
Json Integer(std::uint32_t minimum, std::uint32_t maximum) {
    return {{"type", "integer"}, {"minimum", minimum}, {"maximum", maximum}};
}
Json Schema() {
    Json properties = {
        {"enabled", Toggle()},
        {"captureNoCooldown", Toggle()},
        {"keepRare", Toggle()},
        {"includeBoss", Toggle()},
        {"avoidMimics", Toggle()},
        {"mapScan", Toggle()},
        {"apiProbe", Toggle()},
        {"refreshProbe", Toggle()},
        {"hudProbe", Toggle()},
        {"nativeProbe", Toggle()},
        {"interval", Number(0.2, 5)},
        {"keepPercent", Number(0.1, 50)}};
    Json required = Json::array();
    for (const auto& item : properties.items()) required.push_back(item.key());
    return {{"type", "object"},
            {"properties", std::move(properties)},
            {"required", std::move(required)},
            {"additionalProperties", false}};
}
bool Valid(const Settings& s) {
    return (s.enabled == 0 || s.enabled == 1) && (s.captureNoCooldown == 0 || s.captureNoCooldown == 1) &&
        (s.keepRare == 0 || s.keepRare == 1) && (s.includeBoss == 0 || s.includeBoss == 1) &&
        (s.avoidMimics == 0 || s.avoidMimics == 1) && (s.mapScan == 0 || s.mapScan == 1) &&
        (s.apiProbe == 0 || s.apiProbe == 1) && (s.refreshProbe == 0 || s.refreshProbe == 1) &&
        (s.hudProbe == 0 || s.hudProbe == 1) && (s.nativeProbe == 0 || s.nativeProbe == 1) &&
        std::isfinite(s.interval) && s.interval >= 0.2f && s.interval <= 5 &&
        std::isfinite(s.keepPercent) && s.keepPercent >= 0.1f && s.keepPercent <= 50.f;
}

CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }

// Durable settings live in cabbird.config through the SDK save queue (Worker).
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
    static constexpr std::uint32_t kSchemaVersion = 1;
    const CabbirdConfigServiceV1* config_{};
    std::string id_;
    ConfigSaveQueue queue_;
};

struct AuraIds {
    std::uint32_t element{}, formula{}, rarePetRarity{};
    std::vector<std::uint32_t> protectedPets;
};

// profile/compatibility.profile.json, read through the host profile service.
std::optional<AuraIds> LoadAuraIds(const CabbirdHostApiV1* host) {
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
    AuraIds ids;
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

using native::Object;
using native::Runtime;

Object* EntityData(Runtime& runtime, Object* handle) {
    if (handle == nullptr) return nullptr;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(handle);
    if (klass == nullptr) return nullptr;
    if (!runtime.Value<bool>(runtime.Invoke(runtime.Method(klass, "IsValid", "System.Boolean"), handle)))
        return nullptr;
    auto* entity = runtime.Invoke(
        runtime.Method(klass, "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity"), handle);
    return entity ? runtime.Ref(entity, "data", "@ref") : nullptr;
}

// CombatTools reads the static MainPlayer handle; the method route alone can
// silently resolve to nothing, which is why the cooldown looked dead.
Object* MainPlayer(Runtime& runtime) {
    auto* manager = runtime.Class("Lens.Gameplay.Modules.BigWorld.EntityManager");
    constexpr auto kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    if (auto* field = runtime.TryField(manager, "<MainPlayer>k__BackingField", kHandle, true))
        return EntityData(runtime, runtime.Static<Object*>(field));
    if (auto* field = runtime.TryField(manager, "MainPlayer", kHandle, true))
        return EntityData(runtime, runtime.Static<Object*>(field));
    for (const auto* name : {"get_ControllingEntity", "get_ControllingHeroEntity", "get_MainPlayer"}) {
        if (const auto* method = runtime.TryMethod(manager, name, kHandle, {}, true))
            if (auto* data = EntityData(runtime, runtime.Invoke(method))) return data;
    }
    return nullptr;
}

struct CooldownSnapshot {
    float time{}, remaining{};
    float afterTime{}, afterRemaining{};
    bool cleared{};
};

// PlayerData is the local catch-cooldown owner; this is CombatTools' validated
// field route, kept as data so the cooldown never blocks a capture.
bool ClearCaptureCooldown(Runtime& runtime, CooldownSnapshot* snapshot = nullptr) {
    auto* data = MainPlayer(runtime);
    if (data == nullptr) return false;
    CooldownSnapshot observed;
    observed.time = runtime.Read<float>(data, "<catchCdTime>k__BackingField", "System.Single");
    observed.remaining = runtime.Read<float>(data, "m_catchCoolDown", "System.Single");
    runtime.Set(data, "CatchCDBreakUpdate", "System.Boolean", false);
    if (observed.time > 0.001f || observed.remaining > 0.001f) {
        observed.cleared = true;
        float elapsed = std::max(observed.time, observed.remaining) + 100.0f;
        runtime.Invoke(
            runtime.Method(runtime.Api().v1.il2cpp_object_get_class(data), "UpdateCatchCoolDown",
                "System.Void", {"System.Single"}),
            data, {&elapsed});
        runtime.Set(data, "<catchCdTime>k__BackingField", "System.Single", 0.0f);
        runtime.Set(data, "m_catchCoolDown", "System.Single", 0.0f);
        observed.afterTime = runtime.Read<float>(data, "<catchCdTime>k__BackingField", "System.Single");
        observed.afterRemaining = runtime.Read<float>(data, "m_catchCoolDown", "System.Single");
    }
    if (snapshot != nullptr) *snapshot = observed;
    return true;
}

struct Vec3f {
    float x{}, y{}, z{};
};

bool PlayerPosition(Runtime& runtime, float out[3]) {
    auto* data = MainPlayer(runtime);
    if (data == nullptr) return false;
    auto* box = runtime.Invoke(runtime.Method(runtime.Api().v1.il2cpp_object_get_class(data),
        "GetPosition", "UnityEngine.Vector3"), data);
    if (box == nullptr) return false;
    out[0] = runtime.Read<float>(box, "x", "System.Single");
    out[1] = runtime.Read<float>(box, "y", "System.Single");
    out[2] = runtime.Read<float>(box, "z", "System.Single");
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

struct MapSpecial {
    std::int32_t petId{}, specialType{};
    std::int32_t objectId{};
    double position[3]{};
    float distance{};
    float screen[2]{};
    bool hasScreen{};
    std::string label;
};

// Species names are game data (TDPet ids), not UI copy.
std::string SpecialLabel(std::int32_t petId, std::int32_t specialType) {
    const char* species = nullptr;
    if (petId == 500220) species = "星云伊欧";
    else if (petId == 500313) species = "绒心布里尼";
    static constexpr const char* kTypes[] = {"普通", "异色", "闪光", "闪光异色", "星彩", "闪光星彩"};
    std::string label = species != nullptr ? std::string(species)
                                           : "petId=" + std::to_string(petId);
    if (specialType >= 1 && specialType <= 5) {
        label += "·";
        label += kTypes[specialType];
    }
    return label;
}

// The game's own map UI keeps every special pet of the current map in
// MapStore.m_specialPets, even when the entity is not loaded. WorldMapMgr
// resolves the object id to a world position, so this is the beyond-view
// source without moving the player.
bool ScanMapSpecials(Runtime& runtime, std::vector<MapSpecial>& out, std::string& error) {
    out.clear();
    const auto& api = runtime.Api();
    auto* worldClass = runtime.Class("Lens.Gameplay.Modules.Azur.AzurWorld");
    auto* world = runtime.Invoke(runtime.Method(worldClass, "get_Instance",
        "Lens.Gameplay.Modules.Azur.AzurWorld", {}, true));
    if (world == nullptr) { error = "AzurWorld instance unavailable"; return false; }
    const auto* getMapMgr = runtime.TryMethod(worldClass, "get_MapMgr", "@ref", {}, true);
    auto* manager = getMapMgr ? runtime.Invoke(getMapMgr) : nullptr;
    if (manager == nullptr) { error = "MapManager unavailable"; return false; }
    auto* managerClass = api.v1.il2cpp_object_get_class(manager);
    Object* store = nullptr;
    if (const auto* get = runtime.TryMethod(managerClass, "GetMapStore", "@ref"))
        store = runtime.Invoke(get, manager);
    if (store == nullptr)
        if (const auto* get = runtime.TryMethod(managerClass, "get_mapStore", "@ref"))
            store = runtime.Invoke(get, manager);
    if (store == nullptr) { error = "MapStore unavailable"; return false; }
    auto* storeClass = api.v1.il2cpp_object_get_class(store);
    Object* list = nullptr;
    if (runtime.TryField(storeClass, "m_specialPets", "@ref"))
        list = runtime.Ref(store, "m_specialPets", "@ref");
    if (list == nullptr && runtime.TryField(storeClass, "m_specialPets_sunc", "@ref"))
        list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
    if (list == nullptr) { error = "MapStore.m_specialPets is null"; return false; }
    auto* listClass = api.v1.il2cpp_object_get_class(list);
    const auto count = runtime.Value<std::int32_t>(
        runtime.Invoke(runtime.Method(listClass, "get_Count", "System.Int32"), list));
    if (count < 0 || count > 4096) { error = "special pet list size invalid"; return false; }
    const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref", {"System.Int32"});
    if (item == nullptr) { error = "special pet list get_Item unavailable"; return false; }
    const auto* getWorldMap = runtime.TryMethod(worldClass, "get_WorldMapMgr",
        "Azur.Gameplay.World.WorldMapMgr", {}, true);
    auto* mapMgr = getWorldMap ? runtime.Invoke(getWorldMap) : nullptr;
    const auto* createPos = mapMgr ? runtime.TryMethod(
        api.v1.il2cpp_object_get_class(mapMgr), "GetWorldMapCreatePos", "System.Boolean",
        {"System.Int32", "UnityEngine.Vector3&"}) : nullptr;
    float origin[3]{};
    const bool hasOrigin = PlayerPosition(runtime, origin);
    std::set<std::int32_t> seen;
    for (std::int32_t index = 0; index < count; ++index) {
        try {
            auto* entry = runtime.Invoke(item, list, {&index});
            if (entry == nullptr) continue;
            auto* entryClass = api.v1.il2cpp_object_get_class(entry);
            const auto read = [&](const char* name, std::int32_t& value) {
                const auto* getter = runtime.TryMethod(entryClass, name, "@value");
                if (getter == nullptr) return false;
                const auto type = runtime.TypeName(api.v1.il2cpp_method_get_return_type(getter));
                if (type == "System.UInt32") {
                    value = static_cast<std::int32_t>(runtime.Value<std::uint32_t>(
                        runtime.Invoke(getter, entry)));
                    return true;
                }
                value = runtime.Value<std::int32_t>(runtime.Invoke(getter, entry));
                return true;
            };
            std::int32_t objectId{}, specialType{}, petId{};
            if (!read("get_objId", objectId)) continue;
            if (!read("get_specialType", specialType)) continue;
            read("get_petId", petId);
            if (!seen.insert(objectId).second) continue;
            MapSpecial special;
            special.petId = petId;
            special.specialType = specialType;
            special.objectId = objectId;
            if (specialType > 0) {
                special.label = SpecialLabel(petId, specialType);
            } else if (petId == 500220 || petId == 500313) {
                special.label = SpecialLabel(petId, 0);
            } else {
                special.label = "奇波";
            }
            bool havePosition = false;
            Vec3f position{};
            if (const auto* getPos = runtime.TryMethod(entryClass, "get_pos",
                    "Protocal.Cs.Position")) {
                if (auto* pos = runtime.Invoke(getPos, entry)) {
                    if (const auto* toClient = runtime.TryMethod("ProtoHelper", "ToClientPos",
                            "UnityEngine.Vector3", {"Protocal.Cs.Position"}, true)) {
                        try {
                            auto* boxed = runtime.Invoke(toClient, nullptr, {pos});
                            if (boxed != nullptr) {
                                std::memcpy(&position, runtime.Payload(boxed, sizeof(Vec3f)),
                                    sizeof(Vec3f));
                                havePosition = true;
                            }
                        } catch (...) {}
                    }
                }
            }
            if (!havePosition && createPos != nullptr) {
                std::int32_t id = objectId;
                havePosition = runtime.Value<bool>(
                    runtime.Invoke(createPos, mapMgr, {&id, &position}));
            }
            if (!havePosition) continue;
            special.position[0] = position.x;
            special.position[1] = position.y;
            special.position[2] = position.z;
            if (hasOrigin) {
                const double dx = position.x - origin[0];
                const double dy = position.y - origin[1];
                const double dz = position.z - origin[2];
                special.distance = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
            }
            out.push_back(std::move(special));
        } catch (...) {}
    }
    std::stable_sort(out.begin(), out.end(), [](const MapSpecial& a, const MapSpecial& b) {
        return a.distance < b.distance;
    });
    if (out.size() > 256) out.resize(256);
    return true;
}

bool ProbeKeyword(const char* name) {
    static constexpr const char* kWords[] = {
        "reborn", "respawn", "refresh", "create", "spawn", "sync", "reset", "active",
        "complete", "group", "monster", "request", "update", "mark", "dirty", "clear",
        "reload", "worldobject", "server"};
    std::string lower(name);
    for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    for (const auto* word : kWords)
        if (lower.find(word) != std::string::npos) return true;
    return false;
}

void ProbeSignatures(Runtime& runtime, std::vector<std::string>& lines);
void ProbeHudEvents(Runtime& runtime, std::vector<std::string>& lines);

// Read-only reconnaissance: the method names that look like spawn/refresh APIs.
std::vector<std::string> ProbeApis(Runtime& runtime) {
    const auto& api = runtime.Api();
    const char* classes[] = {
        "Lens.Gameplay.Modules.BigWorld.EntityManager",
        "Azur.Gameplay.World.Service.Map.MapService",
        "Azur.Gameplay.World.Service.Map.ServerMap",
        "Azur.Gameplay.World.Service.Map.LocalMap",
        "Azur.Gameplay.World.WorldMapMgr",
        "Lens.Gameplay.UI.MapStore",
        "Lens.Gameplay.Modules.Azur.AzurWorld"};
    std::vector<std::string> lines;
    for (const auto* full : classes) {
        std::string line = std::string("probe ") + full + ":";
        try {
            auto* klass = runtime.Class(full);
            void* iterator{};
            int shown{};
            while (const auto* method = api.v1.il2cpp_class_get_methods(klass, &iterator)) {
                const char* name = api.v1.il2cpp_method_get_name(method);
                if (name == nullptr || !ProbeKeyword(name)) continue;
                line += " ";
                line += name;
                line += "/";
                line += std::to_string(api.v1.il2cpp_method_get_param_count(method));
                if (++shown >= 40) break;
            }
        } catch (...) { line += " unavailable"; }
        if (line.size() > 1800) line.resize(1800);
        lines.push_back(std::move(line));
    }
    auto* worldClass = runtime.Class("Lens.Gameplay.Modules.Azur.AzurWorld");
    auto* world = runtime.Invoke(runtime.Method(worldClass, "get_Instance",
        "Lens.Gameplay.Modules.Azur.AzurWorld", {}, true));
    for (const auto* getterName : {"get_SpecialMonsterHudManager", "get_EnemyGroupMgr",
             "get_WorldUnitGroupManager"}) {
        try {
            Object* object = nullptr;
            if (const auto* getter = runtime.TryMethod(worldClass, getterName, "@ref", {}, true))
                object = runtime.Invoke(getter);
            if (object == nullptr)
                if (const auto* getter = runtime.TryMethod(worldClass, getterName, "@ref"))
                    object = runtime.Invoke(getter, world);
            if (object == nullptr) {
                lines.push_back(std::string("probe ") + getterName + " unavailable");
                continue;
            }
            std::string line = std::string("probe ") + getterName + "(" +
                runtime.TypeName(object) + "):";
            void* iterator{};
            int shown{};
            while (const auto* method = api.v1.il2cpp_class_get_methods(
                       api.v1.il2cpp_object_get_class(object), &iterator)) {
                const char* name = api.v1.il2cpp_method_get_name(method);
                if (name == nullptr) continue;
                line += " ";
                line += name;
                line += "/";
                line += std::to_string(api.v1.il2cpp_method_get_param_count(method));
                if (++shown >= 60) break;
            }
            if (line.size() > 1800) line.resize(1800);
            lines.push_back(std::move(line));
        } catch (...) {}
    }
    try {
        auto* entry = runtime.Class("Protocal.Cs.WorldSpecialMonster");
        std::string line = "probe Protocal.Cs.WorldSpecialMonster:";
        void* iterator{};
        int shown{};
        while (const auto* method = api.v1.il2cpp_class_get_methods(entry, &iterator)) {
            const char* name = api.v1.il2cpp_method_get_name(method);
            if (name == nullptr) continue;
            const std::string text(name);
            if (text.rfind("set_", 0) != 0 && text.rfind("get_", 0) != 0) continue;
            line += " ";
            line += name;
            line += "/";
            line += std::to_string(api.v1.il2cpp_method_get_param_count(method));
            if (++shown >= 60) break;
        }
        if (line.size() > 1800) line.resize(1800);
        lines.push_back(std::move(line));
    } catch (...) {}
    ProbeSignatures(runtime, lines);
    ProbeHudEvents(runtime, lines);
    return lines;
}

void ProbeHudEvents(Runtime& runtime, std::vector<std::string>& lines) {
    const auto& api = runtime.Api();
    try {
        auto* enumClass = runtime.Class("Azur.Gameplay.GameEvent.EWorldEvent");
        constexpr auto kEnum = "Azur.Gameplay.GameEvent.EWorldEvent";
        for (const auto* name : {"SpecialMonsterDataAdd", "SpecialMonsterAdd",
                "WorldSpecialMonsterAdd", "OnSpecialMonsterDataAdd", "SpecialMonsterRefresh"}) {
            if (auto* field = runtime.TryField(enumClass, name, kEnum, true)) {
                std::int32_t value{};
                api.v1.il2cpp_field_static_get_value(field, &value);
                lines.push_back("hudprobe event " + std::string(name) + "=" +
                    std::to_string(value));
            }
        }
    } catch (...) {}
    try {
        auto* varClass = runtime.Class("Azur.Gameplay.Core.VarList");
        void* iterator{};
        int shown = 0;
        while (auto* method = api.v1.il2cpp_class_get_methods(varClass, &iterator)) {
            const char* name = api.v1.il2cpp_method_get_name(method);
            if (name == nullptr) continue;
            std::string line = "hudprobe varlist ";
            line += name;
            line += "(";
            const auto count = api.v1.il2cpp_method_get_param_count(method);
            for (std::uint32_t index = 0; index < count; ++index) {
                if (index != 0) line += ", ";
                line += runtime.TypeName(api.v1.il2cpp_method_get_param(method, index));
            }
            line += ")";
            lines.push_back(std::move(line));
            if (++shown >= 40) break;
        }
    } catch (...) {}
    try {
        for (const auto* targetType : {
                "Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager.MainScreenTipsTarget",
                "Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager+MainScreenTipsTarget"}) {
            CabbirdIl2CppClassV1* targetClass = nullptr;
            try { targetClass = runtime.Class(targetType); } catch (...) {}
            if (targetClass == nullptr) continue;
            void* iterator{};
            int shown = 0;
            while (auto* method = api.v1.il2cpp_class_get_methods(targetClass, &iterator)) {
                const char* name = api.v1.il2cpp_method_get_name(method);
                if (name == nullptr) continue;
                std::string line = std::string("hudprobe target ") + targetType + "." + name + "(";
                const auto count = api.v1.il2cpp_method_get_param_count(method);
                for (std::uint32_t index = 0; index < count; ++index) {
                    if (index != 0) line += ", ";
                    line += runtime.TypeName(api.v1.il2cpp_method_get_param(method, index));
                }
                line += ")";
                lines.push_back(std::move(line));
                if (++shown >= 40) break;
            }
        }
    } catch (...) {}
}

void ProbeSignatures(Runtime& runtime, std::vector<std::string>& lines) {
    struct Target { const char* type; const char* method; };
    static constexpr Target kTargets[] = {
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "OnSpecialMonsterDataAdd"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "OnSpecialMonsterDataRemove"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "OnKibossMonsterRefreshPos"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "TriggerHud"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "TryBindEntity"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "RefreshTargetPosition"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "CollectActiveMainScreenTipsTargets"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "AddMainScreenTipsTarget"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "RemoveMainScreenTipsTarget"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "TryGetMainScreenTipsTarget"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "SetHeadHudVisible"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "TryGetMainScreenHudVisible"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "ChangeMainScreenTipsState"},
        {"Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager", "SetMainScreenTipsBattleActive"},
        {"Lens.Gameplay.UI.MapStore", "SetSpecialMonsterPos"},
        {"Lens.Gameplay.UI.MapStore", "SyncMarkInfosSpecial"},
        {"Lens.Gameplay.UI.MapStore", "UpsertSpecialMonsterFromMail"},
        {"Lens.Gameplay.UI.MapStore", "ReqWorldMapMarkAdd"},
        {"Lens.Gameplay.UI.MapStore", "ReqWorldMapMarkTracePointSet"},
        {"Lens.Gameplay.UI.MapStore", "SyncMarkInfos"},
        {"Lens.Gameplay.Modules.BigWorld.EntityManager", "CreateKiBoEntity"},
        {"Lens.Gameplay.Modules.BigWorld.EntityManager", "CreateSummonKiBoMonsterEntity"},
        {"Lens.Gameplay.Modules.BigWorld.EntityManager", "OnServerSyncMonster"},
        {"Azur.Gameplay.World.Service.Map.MapService", "RequestRemoteDynamicObjects"},
        {"Azur.Gameplay.World.Service.Map.MapService", "RequestDynamicMapObjectIds"},
        {"Azur.Gameplay.World.Service.Map.MapService", "RefreshMapObjectState"},
        {"Azur.Gameplay.World.Service.Map.MapService", "RefreshMapInfo"},
        {"Azur.Gameplay.World.Service.Map.MapService", "ApplyDynamicWorldObject"},
        {"Azur.Gameplay.World.Service.Map.ServerMap", "UpdateObjectRefreshTime"},
        {"Azur.Gameplay.World.Service.Map.ServerMap", "ResetObjectServerData"},
        {"Azur.Gameplay.World.Service.Map.ServerMap", "CreateServerData"},
        {"Azur.Gameplay.World.WorldMapMgr", "RefreshAllMapObjectState"},
        {"Azur.Gameplay.World.WorldMapMgr", "CreateUnit"},
        {"Azur.Gameplay.World.WorldMapMgr", "CreateDynamicUnit"},
        {"Azur.Gameplay.World.WorldMapMgr", "GetAllEnemyGroupWorldUnitInfoForDebug"},
        {"Lens.Gameplay.Modules.Azur.EnemyGroupManager", "CreateEnemyGroupUnit"},
        {"Lens.Gameplay.Modules.Azur.EnemyGroupManager", "CreateDynamicEmenyGroupUnit"},
        {"Lens.Gameplay.Modules.Azur.EnemyGroupManager", "AddServerDataDynamic"},
        {"Lens.Gameplay.Modules.Azur.EnemyGroupManager", "ServerAddUnit"},
        {"Azur.Gameplay.Core.VarList", "Add"},
        {"Azur.Gameplay.Core.VarList", "Push"},
        {"Azur.Gameplay.Core.VarList", ".ctor"}};
    const auto& api = runtime.Api();
    for (const auto& target : kTargets) {
        try {
            auto* klass = runtime.Class(target.type);
            void* iterator{};
            while (const auto* method = api.v1.il2cpp_class_get_methods(klass, &iterator)) {
                const char* name = api.v1.il2cpp_method_get_name(method);
                if (name == nullptr || std::strcmp(name, target.method) != 0) continue;
                std::string line = std::string("sig ") + target.type + "." + target.method + "(";
                const auto count = api.v1.il2cpp_method_get_param_count(method);
                for (std::uint32_t index = 0; index < count; ++index) {
                    if (index != 0) line += ", ";
                    line += runtime.TypeName(api.v1.il2cpp_method_get_param(method, index));
                }
                line += ") -> " + runtime.TypeName(api.v1.il2cpp_method_get_return_type(method));
                lines.push_back(std::move(line));
            }
        } catch (...) {}
    }
}

std::int32_t MonsterCount(Runtime& runtime) {
    try {
        auto* list = runtime.Invoke(runtime.Method("Lens.Gameplay.Modules.BigWorld.EntityManager",
            "GetAllMonsters",
            "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",
            {}, true));
        if (list == nullptr) return -1;
        auto* klass = runtime.Api().v1.il2cpp_object_get_class(list);
        return runtime.Value<std::int32_t>(
            runtime.Invoke(runtime.Method(klass, "get_Count", "System.Int32"), list));
    } catch (...) { return -1; }
}

Object* AzurWorldInstance(Runtime& runtime) {
    try {
        return runtime.Invoke(runtime.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_Instance",
            "Lens.Gameplay.Modules.Azur.AzurWorld", {}, true));
    } catch (...) { return nullptr; }
}

Object* SceneMapService(Runtime& runtime) {
    auto* world = AzurWorldInstance(runtime);
    if (world == nullptr) return nullptr;
    const auto* getService = runtime.TryMethod(runtime.Api().v1.il2cpp_object_get_class(world),
        "get_service", "Azur.Gameplay.World.Service.SceneService", {}, true);
    auto* scene = getService ? runtime.Invoke(getService) : nullptr;
    return scene ? runtime.Ref(scene, "map", "Azur.Gameplay.World.Service.Map.MapService") : nullptr;
}

Object* MapManager(Runtime& runtime) {
    auto* world = AzurWorldInstance(runtime);
    if (world == nullptr) return nullptr;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(world);
    if (const auto* get = runtime.TryMethod(klass, "get_WorldMapMgr",
            "Azur.Gameplay.World.WorldMapMgr", {}, true))
        if (auto* value = runtime.Invoke(get)) return value;
    if (const auto* get = runtime.TryMethod(klass, "get_MapMgr", "@ref", {}, true))
        if (auto* value = runtime.Invoke(get)) return value;
    if (const auto* get = runtime.TryMethod(klass, "get_WorldMapMgr", "@ref"))
        if (auto* value = runtime.Invoke(get, world)) return value;
    return nullptr;
}

Object* ServerMapOf(Runtime& runtime, Object* map) {
    return map ? runtime.Ref(map, "m_Server", "Azur.Gameplay.World.Service.Map.ServerMap") : nullptr;
}

Object* MapStoreManager(Runtime& runtime) {
    auto* world = AzurWorldInstance(runtime);
    if (world == nullptr) return nullptr;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(world);
    if (const auto* get = runtime.TryMethod(klass, "get_MapMgr", "@ref", {}, true))
        if (auto* value = runtime.Invoke(get)) return value;
    if (const auto* get = runtime.TryMethod(klass, "get_MapMgr", "@ref"))
        if (auto* value = runtime.Invoke(get, world)) return value;
    return nullptr;
}

Object* MapStoreObject(Runtime& runtime) {
    auto* manager = MapStoreManager(runtime);
    if (manager == nullptr) return nullptr;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(manager);
    if (const auto* get = runtime.TryMethod(klass, "GetMapStore", "@ref"))
        if (auto* store = runtime.Invoke(get, manager)) return store;
    if (const auto* get = runtime.TryMethod(klass, "get_mapStore", "@ref"))
        return runtime.Invoke(get, manager);
    return nullptr;
}

Object* MapStoreOf(Runtime& runtime, Object* mapMgr) {
    (void)mapMgr;
    return MapStoreObject(runtime);
}

Object* HudManager(Runtime& runtime) {
    auto* world = AzurWorldInstance(runtime);
    if (world == nullptr) return nullptr;
    const auto* get = runtime.TryMethod(runtime.Api().v1.il2cpp_object_get_class(world),
        "get_SpecialMonsterHudManager", "@ref", {}, true);
    return get ? runtime.Invoke(get) : nullptr;
}

std::int32_t WorldId(Runtime& runtime, Object* world) {
    if (world == nullptr) return 0;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(world);
    if (const auto* get = runtime.TryMethod(klass, "get_CurWorldId", "System.Int32", {}, true))
        return runtime.Value<std::int32_t>(runtime.Invoke(get));
    if (const auto* get = runtime.TryMethod(klass, "get_CurWorldId", "System.Int32"))
        return runtime.Value<std::int32_t>(runtime.Invoke(get, world));
    return 0;
}

std::int32_t FirstGroupObject(Runtime& runtime, Object* map, std::int32_t mapId) {
    if (map == nullptr) return 0;
    auto* typeClass = runtime.Class("Lens.Gameplay.Modules.Azur.EWorldObjectType");
    constexpr auto kType = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
    for (const auto* name : {"FixedEnemies", "RandomEnemies"}) {
        auto* field = runtime.TryField(typeClass, name, kType, true);
        if (field == nullptr) continue;
        auto type = runtime.Static<std::int32_t>(field);
        auto* list = runtime.Invoke(runtime.Method(runtime.Api().v1.il2cpp_object_get_class(map),
            "GetObjectsIdByType", "System.Collections.Generic.List<System.Int32>",
            {"System.Int32", kType}), map, {&mapId, &type});
        if (list == nullptr) continue;
        auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
        const auto count = runtime.Value<std::int32_t>(
            runtime.Invoke(runtime.Method(listClass, "get_Count", "System.Int32"), list));
        if (count <= 0) continue;
        std::int32_t index{};
        return runtime.Value<std::int32_t>(
            runtime.Invoke(runtime.Method(listClass, "get_Item", "System.Int32", {"System.Int32"}),
                list, {&index}));
    }
    return 0;
}

std::int32_t SpecialEntryCount(Runtime& runtime, Object* store) {
    if (store == nullptr) return -1;
    auto* list = runtime.Ref(store, "m_specialPets", "@ref");
    if (list == nullptr) list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
    if (list == nullptr) return -1;
    return runtime.Value<std::int32_t>(runtime.Invoke(
        runtime.Method(runtime.Api().v1.il2cpp_object_get_class(list), "get_Count", "System.Int32"),
        list));
}

std::string SpecialTypeLabel(std::int32_t specialType) {
    switch (specialType) {
        case 1: return "异色";
        case 2: return "闪光";
        case 3: return "闪光异色";
        case 4: return "星彩";
        case 5: return "闪光星彩";
        default: return "奇波";
    }
}

// Fallback when MapStore.m_specialPets is empty: read the server's own object
// data (ObjectServerData._syncData.SpecialType) for every enemy-group object of
// the current map, and ask the server for missing object info.
bool ScanServerSpecials(Runtime& runtime, std::vector<MapSpecial>& out, std::string& error) {
    out.clear();
    auto* map = SceneMapService(runtime);
    if (map == nullptr) { error = "MapService unavailable"; return false; }
    auto* mapMgr = MapManager(runtime);
    auto* server = ServerMapOf(runtime, map);
    auto* world = AzurWorldInstance(runtime);
    std::int32_t mapId = WorldId(runtime, world);
    auto* typeClass = runtime.Class("Lens.Gameplay.Modules.Azur.EWorldObjectType");
    constexpr auto kType = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
    auto* mapClass = runtime.Api().v1.il2cpp_object_get_class(map);
    const auto* getServerData = runtime.TryMethod(mapClass, "GetServerData",
        "Azur.Gameplay.World.Service.Map.ObjectServerData", {"System.Int32"});
    if (getServerData == nullptr) { error = "MapService.GetServerData unavailable"; return false; }
    const auto* createPos = mapMgr ? runtime.TryMethod(
        runtime.Api().v1.il2cpp_object_get_class(mapMgr), "GetWorldMapCreatePos",
        "System.Boolean", {"System.Int32", "UnityEngine.Vector3&"}) : nullptr;
    const auto* requestInfo = server ? runtime.TryMethod(
        runtime.Api().v1.il2cpp_object_get_class(server), "RequestObjectInfoIfNeeded",
        "System.Void", {"System.Int32"}) : nullptr;
    float origin[3]{};
    const bool hasOrigin = PlayerPosition(runtime, origin);
    int requested{};
    for (const auto* name : {"FixedEnemies", "RandomEnemies"}) {
        auto* field = runtime.TryField(typeClass, name, kType, true);
        if (field == nullptr) continue;
        auto type = runtime.Static<std::int32_t>(field);
        auto* list = runtime.Invoke(runtime.Method(mapClass, "GetObjectsIdByType",
            "System.Collections.Generic.List<System.Int32>", {"System.Int32", kType}),
            map, {&mapId, &type});
        if (list == nullptr) continue;
        auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
        const auto count = runtime.Value<std::int32_t>(runtime.Invoke(
            runtime.Method(listClass, "get_Count", "System.Int32"), list));
        const auto* item = runtime.TryMethod(listClass, "get_Item", "System.Int32", {"System.Int32"});
        if (item == nullptr) continue;
        const int limit = count < 256 ? count : 256;
        for (int index = 0; index < limit; ++index) {
            try {
                std::int32_t objectId = runtime.Value<std::int32_t>(
                    runtime.Invoke(item, list, {&index}));
                if (objectId <= 0) continue;
                auto* serverData = runtime.Invoke(getServerData, map, {&objectId});
                if (serverData == nullptr) {
                    if (requestInfo != nullptr && requested < 32) {
                        ++requested;
                        try { runtime.Invoke(requestInfo, server, {&objectId}); } catch (...) {}
                    }
                    continue;
                }
                auto* sync = runtime.Ref(serverData, "_syncData",
                    "Azur.Gameplay.World.Service.Map.SyncData");
                if (sync == nullptr) continue;
                const auto* special = runtime.TryMethod(
                    runtime.Api().v1.il2cpp_object_get_class(sync), "get_SpecialType",
                    "System.Int32");
                if (special == nullptr) continue;
                const auto specialType = runtime.Value<std::int32_t>(
                    runtime.Invoke(special, sync));
                if (specialType <= 0) continue;
                MapSpecial entry;
                entry.specialType = specialType;
                entry.objectId = objectId;
                entry.label = SpecialTypeLabel(specialType);
                Vec3f position{};
                if (createPos != nullptr) {
                    std::int32_t id = objectId;
                    if (!runtime.Value<bool>(runtime.Invoke(createPos, mapMgr, {&id, &position})))
                        continue;
                    entry.position[0] = position.x;
                    entry.position[1] = position.y;
                    entry.position[2] = position.z;
                    if (hasOrigin) {
                        const double dx = position.x - origin[0];
                        const double dy = position.y - origin[1];
                        const double dz = position.z - origin[2];
                        entry.distance = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
                    }
                }
                out.push_back(std::move(entry));
            } catch (...) {}
        }
    }
    if (out.empty()) { error = "no server special groups"; return false; }
    std::stable_sort(out.begin(), out.end(), [](const MapSpecial& a, const MapSpecial& b) {
        return a.distance < b.distance;
    });
    return true;
}

void ProjectSpecialPositions(Runtime& runtime, std::vector<MapSpecial>& specials,
                             float& screenWidth, float& screenHeight) {
    if (specials.empty()) return;
    try {
        auto* camera = runtime.Invoke(runtime.Method("UnityEngine.Camera", "get_main",
            "UnityEngine.Camera", {}, true));
        if (camera == nullptr) return;
        screenWidth = static_cast<float>(runtime.Value<std::int32_t>(runtime.Invoke(
            runtime.Method("UnityEngine.Screen", "get_width", "System.Int32", {}, true))));
        screenHeight = static_cast<float>(runtime.Value<std::int32_t>(runtime.Invoke(
            runtime.Method("UnityEngine.Screen", "get_height", "System.Int32", {}, true))));
        const auto* worldToScreen = runtime.TryMethod(
            runtime.Api().v1.il2cpp_object_get_class(camera), "WorldToScreenPoint",
            "UnityEngine.Vector3", {"UnityEngine.Vector3"});
        if (worldToScreen == nullptr) return;
        for (auto& special : specials) {
            try {
                Vec3f world{static_cast<float>(special.position[0]),
                    static_cast<float>(special.position[1]),
                    static_cast<float>(special.position[2])};
                auto* boxed = runtime.Invoke(worldToScreen, camera, {&world});
                if (boxed == nullptr) continue;
                Vec3f screen{};
                std::memcpy(&screen, runtime.Payload(boxed, sizeof(Vec3f)), sizeof(Vec3f));
                if (!(screen.z > 0.f) || !std::isfinite(screen.x) || !std::isfinite(screen.y))
                    continue;
                special.screen[0] = screen.x;
                special.screen[1] = (screenHeight > 0.f ? screenHeight : 1080.f) - screen.y;
                special.hasScreen = true;
            } catch (...) {}
        }
    } catch (...) {}
}

struct OverlayMark {
    float x{}, y{};
    std::uint32_t color{};
    char text[96]{};
};

struct Marker {
    std::int32_t id{};
    std::string name;
    double position[3]{};
    float distance{};
    bool species{};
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
    const CabbirdUnityEntitiesServiceV1* entities{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    const CabbirdUnityOverlayServiceV1* overlay{};
    CabbirdGenerationHandleV1 window{}, cleanup{}, overlayHandle{};
    bool overlayActive{};
    std::mutex overlayLock;
    OverlayMark overlayMarks[16]{};
    int overlayCount{};
    float overlayScreenW{};
    float overlayScreenH{};
    std::mutex lock;
    Settings settings;
    std::atomic_bool running{};
    std::atomic<std::uint64_t> kills{}, weakened{}, rareFound{}, rareLost{};
    native::Cache cache;
    native_aura::Aura aura;
    bool rareLocks{};
    std::mutex specialLock;
    std::set<std::string> specials;
    std::mutex markerLock;
    std::vector<Marker> markers;
    std::vector<MapSpecial> mapSpecials;
    std::string auraError;
    bool probed{};
    bool drawProbed{};
    bool projectedLogged{};
    Clock::time_point nextDrawLog{};
    bool respawnRan{};
    int lastSpecialCount{-1};
    float screenWidth{};
    float screenHeight{};
    Clock::time_point nextScan{}, nextCapture{}, nextCaptureLog{}, nextRefreshProbe{}, nextHudProbe{},
        nextNativeProbe{}, nextHudRefresh{};
    bool upsertProbed{};
    bool entryDumped{};
    bool nearSkipLogged{};
    int hudLayout{};
    std::string lastError;
};

void Log(Context& c, std::uint32_t level, const std::string& message) {
    if (c.core != nullptr && c.core->log != nullptr)
        c.core->log(c.core->user, level, StringView(message));
}

void ReportError(Context& c, const std::string& error) {
    if (error == c.lastError) return;
    c.lastError = error;
    if (!error.empty()) {
        const std::string_view args[]{error};
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            c.text.Format("log.error", "Gambler's Life failed: {0}", args));
    }
}

CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api == nullptr || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Settings settings;
        { std::scoped_lock guard(c.lock); settings = c.settings; }
        if (!c.running.load(std::memory_order_acquire)) return Ok();
        Runtime runtime(*api, &c.cache);
        const auto now = Clock::now();
        if (settings.captureNoCooldown != 0 && now >= c.nextCapture) {
            c.nextCapture = now + std::chrono::milliseconds(100);
            CooldownSnapshot snapshot;
            try {
                if (!ClearCaptureCooldown(runtime, &snapshot)) {
                    ReportError(c, "capture cooldown: player data is unavailable");
                } else if (snapshot.cleared && now >= c.nextCaptureLog) {
                    c.nextCaptureLog = now + std::chrono::milliseconds(2000);
                    const std::string timeText = std::to_string(snapshot.time);
                    const std::string remainingText = std::to_string(snapshot.remaining);
                    const std::string afterTimeText = std::to_string(snapshot.afterTime);
                    const std::string afterRemainingText = std::to_string(snapshot.afterRemaining);
                    const std::string_view args[]{timeText, remainingText, afterTimeText,
                        afterRemainingText};
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Format("log.capture_clear",
                            "Capture cooldown cleared: {0}/{1} -> {2}/{3}", args));
                }
            }
            catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "capture cooldown update failed"); }
        }
        if (!c.auraError.empty()) return Ok();
        if (settings.enabled == 0) {
            std::scoped_lock guard(c.markerLock);
            c.markers.clear();
            c.mapSpecials.clear();
            return Ok();
        }
        if (now < c.nextScan) return Ok();
        if (settings.mapScan != 0) {
            std::vector<MapSpecial> specials;
            std::string error;
            std::string source = "mapstore";
            try {
                bool ok = ScanMapSpecials(runtime, specials, error) && !specials.empty();
                if (!ok) {
                    std::vector<MapSpecial> fallback;
                    std::string fallbackError;
                    if (ScanServerSpecials(runtime, fallback, fallbackError) && !fallback.empty()) {
                        specials = std::move(fallback);
                        source = "server";
                        ok = true;
                    } else if (!fallbackError.empty()) {
                        error = fallbackError;
                    }
                }
                float screenWidth{};
                float screenHeight{};
                ProjectSpecialPositions(runtime, specials, screenWidth, screenHeight);
                {
                    std::scoped_lock guard(c.overlayLock);
                    c.overlayScreenW = screenWidth;
                    c.overlayScreenH = screenHeight;
                    c.overlayCount = 0;
                    for (const auto& special : specials) {
                        if (!special.hasScreen || c.overlayCount >= 16) continue;
                        auto& mark = c.overlayMarks[c.overlayCount++];
                        mark.x = special.screen[0];
                        mark.y = special.screen[1];
                        mark.color = special.specialType > 0
                            ? CABBIRD_RGBA_V1(255, 120, 40, 255)
                            : CABBIRD_RGBA_V1(120, 200, 255, 255);
                        std::snprintf(mark.text, sizeof(mark.text), "%s %.0fm",
                            special.label.c_str(), special.distance);
                    }
                }
                {
                    std::scoped_lock guard(c.markerLock);
                    c.mapSpecials = std::move(specials);
                    c.screenWidth = screenWidth;
                    c.screenHeight = screenHeight;
                }
                const int count = static_cast<int>(c.mapSpecials.size());
                if (count != c.lastSpecialCount) {
                    c.lastSpecialCount = count;
                    const std::string countText = std::to_string(count);
                    const std::string_view args[]{countText, source};
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Format("log.map_scan_source",
                            "Beyond-view: {0} special pets ({1})", args));
                }
                if (!c.projectedLogged && !c.mapSpecials.empty()) {
                    c.projectedLogged = true;
                    int projected = 0;
                    {
                        std::scoped_lock guard(c.markerLock);
                        for (const auto& special : c.mapSpecials)
                            if (special.hasScreen) ++projected;
                    }
                    const std::string text = "project diag: entries=" + std::to_string(count) +
                        " projected=" + std::to_string(projected) +
                        " screen=" + std::to_string(static_cast<int>(screenWidth)) + "x" +
                        std::to_string(static_cast<int>(screenHeight));
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, text);
                }
                if (!ok && !error.empty()) ReportError(c, error);
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "map special scan failed"); }
        } else {
            std::scoped_lock guard(c.markerLock);
            c.mapSpecials.clear();
        }
        if (settings.apiProbe != 0 && !c.probed) {
            c.probed = true;
            try {
                for (const auto& line : ProbeApis(runtime))
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, line);
            } catch (...) {}
        }
        if (settings.refreshProbe == 0) c.respawnRan = false;
        if (settings.refreshProbe != 0 && !c.respawnRan) {
            c.respawnRan = true;
            try {
                const auto before = MonsterCount(runtime);
                if (before > 200) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Text("log.respawn_skip", "Respawn probe skipped: too many monsters"));
                } else {
                    auto* world = AzurWorldInstance(runtime);
                    auto* map = SceneMapService(runtime);
                    auto* server = ServerMapOf(runtime, map);
                    std::int32_t mapId = WorldId(runtime, world);
                    std::int32_t objectId = FirstGroupObject(runtime, map, mapId);
                    std::string detail = "map=" + std::to_string(mapId) + " obj=none";
                    if (objectId > 0 && map != nullptr && server != nullptr) {
                        runtime.Invoke(runtime.Method(runtime.Api().v1.il2cpp_object_get_class(server),
                            "ResetObjectServerData", "System.Void", {"System.Int32"}),
                            server, {&objectId});
                        auto* data = runtime.Invoke(runtime.Method(
                            runtime.Api().v1.il2cpp_object_get_class(server), "CreateServerData",
                            "Azur.Gameplay.World.Service.Map.ObjectServerData", {"System.Int32"}),
                            server, {&objectId});
                        bool active = true, create = true;
                        std::uint64_t sequence{};
                        runtime.Invoke(runtime.Method(runtime.Api().v1.il2cpp_object_get_class(map),
                            "RefreshMapObjectState", "System.Void",
                            {"System.Int32", "Azur.Gameplay.World.Service.Map.ObjectServerData",
                             "System.Boolean", "System.Boolean", "System.UInt64"}),
                            map, {&objectId, data, &active, &create, &sequence});
                        try {
                            if (const auto* request = runtime.TryMethod(
                                    runtime.Api().v1.il2cpp_object_get_class(map),
                                    "RequestRemoteDynamicObjects", "System.Void",
                                    {"System.Int32", "System.Action<System.Int32>"}))
                                runtime.Invoke(request, map, {&objectId, nullptr});
                        } catch (...) {}
                        detail = "map=" + std::to_string(mapId) + " obj=" + std::to_string(objectId);
                    }
                    const auto after = MonsterCount(runtime);
                    const std::string beforeText = std::to_string(before);
                    const std::string afterText = std::to_string(after);
                    const std::string_view args[]{detail, beforeText, afterText};
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Format("log.respawn_probe",
                            "Respawn probe one-shot {0}: monsters {1} -> {2}", args));
                }
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "respawn probe failed"); }
        }
        if (settings.hudProbe != 0 && now >= c.nextHudProbe) {
            c.nextHudProbe = now + std::chrono::seconds(15);
            try {
                auto* mapMgr = MapManager(runtime);
                if (mapMgr == nullptr) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Text("log.hud_stage", "HUD stage: MapManager is null"));
                } else {
                    auto* store = MapStoreOf(runtime, mapMgr);
                    if (store == nullptr) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            c.text.Text("log.hud_stage", "HUD stage: MapStore is null"));
                    } else {
                        const auto before = SpecialEntryCount(runtime, store);
                        auto* list = runtime.Ref(store, "m_specialPets", "@ref");
                        if (list == nullptr) list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                        int count = 0;
                        int moved = 0;
                        if (list == nullptr) {
                            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                c.text.Text("log.hud_stage", "HUD stage: m_specialPets is null"));
                        } else {
                            auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
                            count = runtime.Value<std::int32_t>(runtime.Invoke(
                                runtime.Method(listClass, "get_Count", "System.Int32"), list));
                            const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref",
                                {"System.Int32"});
                            const auto* createPos = runtime.TryMethod(
                                runtime.Api().v1.il2cpp_object_get_class(mapMgr),
                                "GetWorldMapCreatePos", "System.Boolean",
                                {"System.Int32", "UnityEngine.Vector3&"});
                            const auto* setPos = runtime.TryMethod(
                                runtime.Api().v1.il2cpp_object_get_class(store),
                                "SetSpecialMonsterPos", "System.Void",
                                {"Protocal.Cs.WorldSpecialMonster", "UnityEngine.Vector3"});
                            if (item != nullptr && createPos != nullptr && setPos != nullptr) {
                                const int limit = count < 16 ? count : 16;
                                for (int index = 0; index < limit; ++index) {
                                    try {
                                        auto* entry = runtime.Invoke(item, list, {&index});
                                        if (entry == nullptr) continue;
                                        const auto* getObj = runtime.TryMethod(
                                            runtime.Api().v1.il2cpp_object_get_class(entry),
                                            "get_objId", "@value");
                                        if (getObj == nullptr) continue;
                                        std::int32_t entryObject = runtime.Value<std::int32_t>(
                                            runtime.Invoke(getObj, entry));
                                        if (entryObject <= 0) continue;
                                        Vec3f position{};
                                        if (!runtime.Value<bool>(runtime.Invoke(createPos, mapMgr,
                                                {&entryObject, &position})))
                                            continue;
                                        runtime.Invoke(setPos, store, {entry, &position});
                                        ++moved;
                                    } catch (...) {}
                                }
                            }
                        }
                        bool visible = false;
                        if (auto* hud = HudManager(runtime)) {
                            if (const auto* trigger = runtime.TryMethod(
                                    runtime.Api().v1.il2cpp_object_get_class(hud),
                                    "TriggerHud", "System.Boolean"))
                                visible = runtime.Value<bool>(runtime.Invoke(trigger, hud));
                        }
                        const auto after = SpecialEntryCount(runtime, store);
                        const std::string beforeText = std::to_string(before);
                        const std::string afterText = std::to_string(after);
                        const std::string countText = std::to_string(count);
                        const std::string movedText = std::to_string(moved);
                        const std::string_view args[]{beforeText, afterText, countText,
                            movedText, visible ? "1" : "0"};
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            c.text.Format("log.hud_probe",
                                "HUD probe: entries {0}->{1} count={2} moved={3} trigger={4}", args));
                    }
                }
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "hud probe failed"); }
        }
        if (settings.nativeProbe != 0 && now >= c.nextNativeProbe) {
            c.nextNativeProbe = now + std::chrono::seconds(15);
            try {
                auto* store = MapStoreObject(runtime);
                if (store != nullptr) {
                    const auto before = SpecialEntryCount(runtime, store);
                    const auto mapId = WorldId(runtime, AzurWorldInstance(runtime));
                    std::int32_t objectId = 0;
                    {
                        std::scoped_lock guard(c.markerLock);
                        for (const auto& special : c.mapSpecials) {
                            if (special.objectId > 0) {
                                objectId = special.objectId;
                                break;
                            }
                        }
                    }
                    if (objectId <= 0)
                        objectId = FirstGroupObject(runtime, SceneMapService(runtime), mapId);
                    float player[3]{};
                    PlayerPosition(runtime, player);
                    Vec3f position{player[0] + 2.0f, player[1], player[2]};
                    if (!c.upsertProbed) {
                        c.upsertProbed = true;
                        const auto beforeProbe = SpecialEntryCount(runtime, store);
                        bool constructed = false;
                        if (auto* constructedEntry =
                                runtime.New("Protocal.Cs.WorldSpecialMonster")) {
                            auto* entryClass =
                                runtime.Api().v1.il2cpp_object_get_class(constructedEntry);
                            const auto setInt = [&](const char* name, std::uint32_t value) -> bool {
                                if (const auto* method = runtime.TryMethod(entryClass, name,
                                        "System.Void", {"System.UInt32"})) {
                                    std::uint32_t argument = value;
                                    try { runtime.Invoke(method, constructedEntry, {&argument}); return true; }
                                    catch (...) {}
                                }
                                if (const auto* method = runtime.TryMethod(entryClass, name,
                                        "System.Void", {"System.Int32"})) {
                                    std::int32_t argument = static_cast<std::int32_t>(value);
                                    try { runtime.Invoke(method, constructedEntry, {&argument}); return true; }
                                    catch (...) {}
                                }
                                return false;
                            };
                            const auto setBool = [&](const char* name, bool value) -> bool {
                                const auto* method = runtime.TryMethod(entryClass, name,
                                    "System.Void", {"System.Boolean"});
                                if (method == nullptr) return false;
                                try { runtime.Invoke(method, constructedEntry, {&value}); return true; }
                                catch (...) { return false; }
                            };
                            setInt("set_mapId", mapId);
                            setInt("set_objId", objectId > 0 ? objectId : 0);
                            setInt("set_petId", 500220);
                            setInt("set_specialType", 1);
                            setInt("set_groupId", objectId > 0 ? objectId : 0);
                            setInt("set_index", 0);
                            setBool("set_isRandomMonster", true);
                            setBool("set_init", true);
                            if (const auto* toServer = runtime.TryMethod("ProtoHelper",
                                    "ToServerPos", "Protocal.Cs.Position",
                                    {"UnityEngine.Vector3"}, true)) {
                                try {
                                    if (auto* serverPosition = runtime.Invoke(toServer, nullptr,
                                            {&position})) {
                                        if (const auto* setPosition = runtime.TryMethod(
                                                entryClass, "set_pos", "System.Void",
                                                {"Protocal.Cs.Position"}))
                                            runtime.Invoke(setPosition, constructedEntry,
                                                {serverPosition});
                                    }
                                } catch (...) {}
                            }
                            auto* addList = runtime.Ref(store, "m_specialPets", "@ref");
                            if (addList == nullptr)
                                addList = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                            if (addList != nullptr) {
                                const auto* add = runtime.TryMethod(
                                    runtime.Api().v1.il2cpp_object_get_class(addList), "Add",
                                    "System.Void", {"Protocal.Cs.WorldSpecialMonster"});
                                if (add != nullptr) {
                                    try {
                                        runtime.Invoke(add, addList, {constructedEntry});
                                        constructed = true;
                                    } catch (...) {}
                                }
                            }
                        }
                        const auto afterProbe = SpecialEntryCount(runtime, store);
                        if (constructed) {
                            const std::string afterText = std::to_string(afterProbe);
                            const std::string_view constructArgs[]{afterText};
                            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                c.text.Format("log.construct",
                                    "construct entry ok: total={0}", constructArgs));
                        } else {
                            const std::string beforeText = std::to_string(beforeProbe);
                            const std::string afterText = std::to_string(afterProbe);
                            const std::string_view probeArgs[]{beforeText, afterText};
                            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                c.text.Format("log.upsert_reject",
                                    "upsert probe rejected: {0} -> {1}", probeArgs));
                        }
                        auto* probeList = runtime.Ref(store, "m_specialPets", "@ref");
                        if (probeList == nullptr)
                            probeList = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                        if (probeList != nullptr) {
                            auto* listClass = runtime.Api().v1.il2cpp_object_get_class(probeList);
                            const auto probeCount = runtime.Value<std::int32_t>(runtime.Invoke(
                                runtime.Method(listClass, "get_Count", "System.Int32"), probeList));
                            if (probeCount > 0) {
                                std::int32_t probeIndex = probeCount - 1;
                                auto* entry = runtime.Invoke(runtime.Method(listClass, "get_Item",
                                    "@ref", {"System.Int32"}), probeList, {&probeIndex});
                                if (entry != nullptr) {
                                    auto* entryClass =
                                        runtime.Api().v1.il2cpp_object_get_class(entry);
                                    const auto read = [&](const char* name) -> std::string {
                                        const auto* getter = runtime.TryMethod(entryClass, name,
                                            "@value");
                                        if (getter == nullptr) return "?";
                                        try {
                                            const auto type = runtime.TypeName(
                                                runtime.Api().v1.il2cpp_method_get_return_type(
                                                    getter));
                                            if (type == "System.Int64" || type == "System.UInt64")
                                                return std::to_string(
                                                    runtime.Value<std::uint64_t>(
                                                        runtime.Invoke(getter, entry)));
                                            if (type == "System.UInt32")
                                                return std::to_string(
                                                    runtime.Value<std::uint32_t>(
                                                        runtime.Invoke(getter, entry)));
                                            return std::to_string(runtime.Value<std::int32_t>(
                                                runtime.Invoke(getter, entry)));
                                        } catch (...) { return "!"; }
                                    };
                                    const std::string objText = read("get_objId");
                                    const std::string petText = read("get_petId");
                                    const std::string typeText = read("get_specialType");
                                    const std::string mapText = read("get_mapId");
                                    const std::string expireText = read("get_expireTime");
                                    const std::string indexText = read("get_index");
                                    const std::string groupText = read("get_groupId");
                                    const std::string randomText = read("get_isRandomMonster");
                                    const std::string_view args1[]{objText, petText, typeText,
                                        mapText};
                                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                        c.text.Format("log.upsert_map",
                                            "upsert map: obj={0} pet={1} type={2} map={3}",
                                            args1));
                                    const std::string_view args2[]{expireText, indexText,
                                        groupText, randomText};
                                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                        c.text.Format("log.upsert_map2",
                                            "upsert map: expire={0} index={1} group={2} "
                                            "random={3}", args2));
                                }
                            }
                        }
                    }
                    if (!c.entryDumped) {
                        auto* dumpList = runtime.Ref(store, "m_specialPets", "@ref");
                        if (dumpList == nullptr)
                            dumpList = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                        if (dumpList != nullptr) {
                            auto* listClass = runtime.Api().v1.il2cpp_object_get_class(dumpList);
                            const auto dumpCount = runtime.Value<std::int32_t>(runtime.Invoke(
                                runtime.Method(listClass, "get_Count", "System.Int32"), dumpList));
                            const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref",
                                {"System.Int32"});
                            const int dumpStart = dumpCount > 3 ? dumpCount - 3 : 0;
                            if (dumpCount > 0) c.entryDumped = true;
                            for (int index = dumpStart; index < dumpCount && item != nullptr;
                                 ++index) {
                                try {
                                    auto* entry = runtime.Invoke(item, dumpList, {&index});
                                    if (entry == nullptr) continue;
                                    auto* entryClass =
                                        runtime.Api().v1.il2cpp_object_get_class(entry);
                                    const auto read = [&](const char* name) -> std::string {
                                        const auto* getter = runtime.TryMethod(entryClass, name,
                                            "@value");
                                        if (getter == nullptr) return "?";
                                        try {
                                            const auto type = runtime.TypeName(
                                                runtime.Api().v1.il2cpp_method_get_return_type(
                                                    getter));
                                            if (type == "System.Int64" || type == "System.UInt64")
                                                return std::to_string(
                                                    runtime.Value<std::uint64_t>(
                                                        runtime.Invoke(getter, entry)));
                                            if (type == "System.UInt32")
                                                return std::to_string(
                                                    runtime.Value<std::uint32_t>(
                                                        runtime.Invoke(getter, entry)));
                                            if (type == "System.Boolean")
                                                return runtime.Value<bool>(
                                                    runtime.Invoke(getter, entry)) ? "1" : "0";
                                            return std::to_string(runtime.Value<std::int32_t>(
                                                runtime.Invoke(getter, entry)));
                                        } catch (...) { return "!"; }
                                    };
                                    std::string positionText = "?";
                                    if (const auto* getPos = runtime.TryMethod(entryClass,
                                            "get_pos", "Protocal.Cs.Position")) {
                                        if (auto* pos = runtime.Invoke(getPos, entry)) {
                                            auto* posClass =
                                                runtime.Api().v1.il2cpp_object_get_class(pos);
                                            const auto coord = [&](const char* name) -> std::string {
                                                const auto* getter = runtime.TryMethod(posClass,
                                                    name, "@value");
                                                if (getter == nullptr) return "?";
                                                try {
                                                    return std::to_string(
                                                        runtime.Value<std::int32_t>(
                                                            runtime.Invoke(getter, pos)));
                                                } catch (...) { return "!"; }
                                            };
                                            positionText = coord("get_x") + "," + coord("get_y") +
                                                "," + coord("get_z");
                                        }
                                    }
                                    const std::string indexText = std::to_string(index);
                                    const std::string objText = read("get_objId");
                                    const std::string petText = read("get_petId");
                                    const std::string typeText = read("get_specialType");
                                    const std::string mapText = read("get_mapId");
                                    const std::string expireText = read("get_expireTime");
                                    const std::string groupText = read("get_groupId");
                                    const std::string randomText = read("get_isRandomMonster");
                                    const std::string_view args1[]{indexText, objText, petText,
                                        typeText};
                                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                        c.text.Format("log.entry_dump",
                                            "special entry[{0}]: obj={1} pet={2} type={3}",
                                            args1));
                                    const std::string_view args2[]{indexText, mapText,
                                        expireText, groupText};
                                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                        c.text.Format("log.entry_dump2",
                                            "special entry[{0}]: map={1} expire={2} group={3}",
                                            args2));
                                    const std::string_view args3[]{indexText, randomText,
                                        positionText};
                                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                        c.text.Format("log.entry_dump3",
                                            "special entry[{0}]: random={1} pos={2}",
                                            args3));
                                } catch (...) {}
                            }
                        }
                    }
                    std::uint32_t first = 0;
                    std::uint32_t second = 0;
                    std::uint32_t third = 0;
                    std::uint32_t fourth = 0;
                    const int variant = 3;
                    first = 500220;
                    second = 1;
                    third = static_cast<std::uint32_t>(mapId);
                    fourth = 0;
                    bool called = false;
                    if (const auto* upsert = runtime.TryMethod(
                            runtime.Api().v1.il2cpp_object_get_class(store),
                            "UpsertSpecialMonsterFromMail", "System.Void",
                            {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32",
                             "UnityEngine.Vector3"})) {
                        runtime.Invoke(upsert, store, {&first, &second, &third, &fourth, &position});
                        called = true;
                    }
                    const auto afterUpsert = SpecialEntryCount(runtime, store);
                    int targetState = -1;
                    bool targetVisible = false;
                    Vec3f targetPosition{};
                    if (auto* hud = HudManager(runtime)) {
                        auto* hudClass = runtime.Api().v1.il2cpp_object_get_class(hud);
                        std::int32_t targetId = objectId;
                        if (const auto* add = runtime.TryMethod(hudClass,
                                "AddMainScreenTipsTarget", "System.Void", {"System.Int32"})) {
                            try { runtime.Invoke(add, hud, {&targetId}); } catch (...) {}
                        }
                        if (const auto* refresh = runtime.TryMethod(hudClass,
                                "RefreshMainScreenTipsTarget", "System.Void", {"System.Int32"})) {
                            try { runtime.Invoke(refresh, hud, {&targetId}); } catch (...) {}
                        }
                        if (const auto* getTarget = runtime.TryMethod(hudClass,
                                "TryGetMainScreenTipsTarget", "System.Boolean",
                                {"System.Int32", "UnityEngine.Vector3&", "System.Int32&",
                                 "Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager."
                                 "EMainScreenTipsState&"})) {
                            try {
                                std::int32_t targetIndex{};
                                std::int32_t stateValue{};
                                targetVisible = runtime.Value<bool>(runtime.Invoke(getTarget, hud,
                                    {&targetId, &targetPosition, &targetIndex, &stateValue}));
                                targetState = stateValue;
                            } catch (...) {}
                        }
                    }
                    if (targetVisible || targetState >= 0) {
                        bool battleActive = false;
                        bool stateChanged = false;
                        bool headChanged = false;
                        bool bound = false;
                        bool hudMethod = false;
                        bool hudValue = false;
                        if (auto* hud = HudManager(runtime)) {
                            auto* hudClass = runtime.Api().v1.il2cpp_object_get_class(hud);
                            std::int32_t targetId = objectId;
                            if (const auto* battle = runtime.TryMethod(hudClass,
                                    "SetMainScreenTipsBattleActive", "System.Void",
                                    {"System.Boolean"})) {
                                bool wanted = true;
                                try { runtime.Invoke(battle, hud, {&wanted}); battleActive = true; }
                                catch (...) {}
                            }
                            if (const auto* getHud = runtime.TryMethod(hudClass,
                                    "TryGetMainScreenHudVisible", "System.Boolean",
                                    {"System.Int32", "System.Boolean&"})) {
                                bool visibleValue = false;
                                try {
                                    hudMethod = runtime.Value<bool>(runtime.Invoke(getHud, hud,
                                        {&targetId, &visibleValue}));
                                    hudValue = visibleValue;
                                } catch (...) {}
                            }
                            try {
                                auto* targetClass = runtime.Class(
                                    "Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager."
                                    "MainScreenTipsTarget");
                                const auto targetSize =
                                    runtime.Api().il2cpp_class_instance_size(targetClass);
                                if (targetSize > 0) {
                                    std::vector<std::uint64_t> storage(
                                        static_cast<std::size_t>(targetSize) / 8 + 2, 0);
                                    void* raw = storage.data();
                                    if (const auto* ctor = runtime.TryMethod(targetClass, ".ctor",
                                            "System.Void")) {
                                        try {
                                            runtime.Invoke(ctor,
                                                reinterpret_cast<Object*>(raw));
                                        } catch (...) {}
                                    }
                                    const auto* change = runtime.TryMethod(hudClass,
                                        "ChangeMainScreenTipsState", "System.Void",
                                        {"Lens.Gameplay.Modules.Azur.WorldHud."
                                         "SpecialMonsterHudManager.MainScreenTipsTarget",
                                         "Lens.Gameplay.Modules.Azur.WorldHud."
                                         "SpecialMonsterHudManager.EMainScreenTipsState"});
                                    if (change != nullptr) {
                                        std::int32_t stateValue = 1;
                                        try {
                                            runtime.Invoke(change, hud, {raw, &stateValue});
                                            stateChanged = true;
                                        } catch (...) {}
                                    }
                                    const auto* setHead = runtime.TryMethod(hudClass,
                                        "SetHeadHudVisible", "System.Void",
                                        {"Lens.Gameplay.Modules.Azur.WorldHud."
                                         "SpecialMonsterHudManager.MainScreenTipsTarget",
                                         "System.Boolean"});
                                    if (setHead != nullptr) {
                                        bool wanted = true;
                                        try {
                                            runtime.Invoke(setHead, hud, {raw, &wanted});
                                            headChanged = true;
                                        } catch (...) {}
                                    }
                                    if (const auto* bind = runtime.TryMethod(hudClass,
                                            "TryBindEntity", "System.Boolean",
                                            {"Lens.Gameplay.Modules.Azur.WorldHud."
                                             "SpecialMonsterHudManager.MainScreenTipsTarget"})) {
                                        try {
                                            bound = runtime.Value<bool>(
                                                runtime.Invoke(bind, hud, {raw}));
                                        } catch (...) {}
                                    }
                                }
                            } catch (...) {}
                        }
                        const std::string stateText = std::to_string(targetState);
                        const std::string visibleText = targetVisible ? "1" : "0";
                        const std::string posText = std::to_string(static_cast<int>(targetPosition.x)) +
                            "," + std::to_string(static_cast<int>(targetPosition.y)) + "," +
                            std::to_string(static_cast<int>(targetPosition.z));
                        const std::string_view args[]{visibleText, stateText, posText,
                            headChanged ? "1" : "0", battleActive ? "1" : "0",
                            stateChanged ? "1" : "0", hudMethod ? "1" : "0",
                            hudValue ? "1" : "0", bound ? "1" : "0"};
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            c.text.Format("log.hud_target",
                                "HUD target visible={0} state={1} pos={2} head={3} battle={4} "
                                "stateSet={5} hudMethod={6} hudValue={7} bind={8}", args));
                    }
                    int eventState = 0;
                    if (called && variant == 3) {
                        auto* list = runtime.Ref(store, "m_specialPets", "@ref");
                        if (list == nullptr) list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                        if (list != nullptr) {
                            auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
                            const auto entryCount = runtime.Value<std::int32_t>(runtime.Invoke(
                                runtime.Method(listClass, "get_Count", "System.Int32"), list));
                            if (entryCount > 0) {
                                std::int32_t entryIndex = entryCount - 1;
                                auto* entry = runtime.Invoke(runtime.Method(listClass, "get_Item",
                                    "@ref", {"System.Int32"}), list, {&entryIndex});
                                if (entry != nullptr) {
                                    if (const auto* setPosition = runtime.TryMethod(
                                            runtime.Api().v1.il2cpp_object_get_class(store),
                                            "SetSpecialMonsterPos", "System.Void",
                                            {"Protocal.Cs.WorldSpecialMonster",
                                             "UnityEngine.Vector3"}))
                                        runtime.Invoke(setPosition, store, {entry, &position});
                                    auto* varList = runtime.New("Azur.Gameplay.Core.VarList");
                                    bool added = false;
                                    const int layout = c.hudLayout % 3;
                                    ++c.hudLayout;
                                    if (varList != nullptr) {
                                        eventState = 1;
                                        auto* varClass = runtime.Api().v1.il2cpp_object_get_class(varList);
                                        const auto findByNameParams = [&](const char* name,
                                                std::initializer_list<const char*> params)
                                            -> const CabbirdMethodInfoV1* {
                                            void* iterator{};
                                            while (auto* method =
                                                runtime.Api().v1.il2cpp_class_get_methods(varClass,
                                                    &iterator)) {
                                                const char* methodName =
                                                    runtime.Api().v1.il2cpp_method_get_name(method);
                                                if (methodName == nullptr ||
                                                    std::strcmp(methodName, name) != 0)
                                                    continue;
                                                if (runtime.Api().v1.il2cpp_method_get_param_count(
                                                        method) != params.size())
                                                    continue;
                                                std::uint32_t index = 0;
                                                bool match = true;
                                                for (const auto* expected : params) {
                                                    if (runtime.TypeName(runtime.Api().v1.
                                                            il2cpp_method_get_param(method, index)) !=
                                                        expected) {
                                                        match = false;
                                                        break;
                                                    }
                                                    ++index;
                                                }
                                                if (match) return method;
                                            }
                                            return nullptr;
                                        };
                                        const auto* addObject =
                                            findByNameParams("AddObject", {"System.Object"});
                                        const auto* addInt =
                                            findByNameParams("AddInt", {"System.Int32"});
                                        std::int32_t mapValue = mapId;
                                        if (layout == 1 && addInt != nullptr)
                                            runtime.Invoke(addInt, varList, {&mapValue});
                                        if (addObject != nullptr) {
                                            runtime.Invoke(addObject, varList, {entry});
                                            added = true;
                                        }
                                        if (layout == 2 && addInt != nullptr)
                                            runtime.Invoke(addInt, varList, {&mapValue});
                                    }
                                    if (added) {
                                        eventState = 2;
                                        if (auto* hud = HudManager(runtime)) {
                                            auto* hudClass =
                                                runtime.Api().v1.il2cpp_object_get_class(hud);
                                            if (const auto* event = runtime.TryMethod(hudClass,
                                                    "OnSpecialMonsterDataAdd", "System.Void",
                                                    {"Azur.Gameplay.GameEvent.EWorldEvent",
                                                     "Azur.Gameplay.Core.VarList"})) {
                                                eventState = 3;
                                                std::int32_t eventValue = 518;
                                                runtime.Invoke(event, hud, {&eventValue, varList});
                                                eventState = 4;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    bool visible = false;
                    if (auto* hud = HudManager(runtime)) {
                        if (const auto* trigger = runtime.TryMethod(
                                runtime.Api().v1.il2cpp_object_get_class(hud),
                                "TriggerHud", "System.Boolean"))
                            visible = runtime.Value<bool>(runtime.Invoke(trigger, hud));
                        const float rangeSquared = 5000.f * 5000.f;
                        for (const auto* fieldName : {"m_MainScreenOuterDistanceSqr",
                                "m_MainScreenHudDistanceSqr"}) {
                            try {
                                runtime.Set<float>(hud, fieldName, "System.Single",
                                    rangeSquared);
                            } catch (...) {}
                        }
                    }
                    const auto after = SpecialEntryCount(runtime, store);
                    const std::string variantText = std::to_string(variant);
                    const std::string beforeText = std::to_string(before);
                    const std::string afterText = std::to_string(after);
                    const std::string calledText = called ? "1" : "0";
                    const std::string eventText = std::to_string(eventState);
                    const std::string layoutText = std::to_string(c.hudLayout);
                    const std::string_view args[]{variantText, calledText, beforeText, afterText,
                        visible ? "1" : "0", eventText, layoutText};
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Format("log.hud_upsert",
                            "HUD upsert v{0} called={1}: entries {2}->{3} trigger={4} event={5} layout={6}",
                            args));
                }
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "hud upsert failed"); }
        }
        if (settings.nativeProbe != 0 && now >= c.nextHudRefresh) {
            c.nextHudRefresh = now + std::chrono::milliseconds(100);
            try {
                auto* store = MapStoreObject(runtime);
                if (store != nullptr) {
                    auto* list = runtime.Ref(store, "m_specialPets", "@ref");
                    if (list == nullptr) list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                    auto* mapMgr = MapManager(runtime);
                    if (list != nullptr && mapMgr != nullptr) {
                        auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
                        const auto count = runtime.Value<std::int32_t>(runtime.Invoke(
                            runtime.Method(listClass, "get_Count", "System.Int32"), list));
                        const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref",
                            {"System.Int32"});
                        const auto* createPos = runtime.TryMethod(
                            runtime.Api().v1.il2cpp_object_get_class(mapMgr),
                            "GetWorldMapCreatePos", "System.Boolean",
                            {"System.Int32", "UnityEngine.Vector3&"});
                        const auto* setPos = runtime.TryMethod(
                            runtime.Api().v1.il2cpp_object_get_class(store),
                            "SetSpecialMonsterPos", "System.Void",
                            {"Protocal.Cs.WorldSpecialMonster", "UnityEngine.Vector3"});
                        if (item != nullptr && createPos != nullptr && setPos != nullptr) {
                            const int limit = count < 8 ? count : 8;
                            for (int index = 0; index < limit; ++index) {
                                try {
                                    auto* entry = runtime.Invoke(item, list, {&index});
                                    if (entry == nullptr) continue;
                                    const auto* getObject = runtime.TryMethod(
                                        runtime.Api().v1.il2cpp_object_get_class(entry),
                                        "get_objId", "@value");
                                    if (getObject == nullptr) continue;
                                    std::int32_t objectValue = runtime.Value<std::int32_t>(
                                        runtime.Invoke(getObject, entry));
                                    if (objectValue <= 0) continue;
                                    Vec3f markPosition{};
                                    if (!runtime.Value<bool>(runtime.Invoke(createPos, mapMgr,
                                            {&objectValue, &markPosition})))
                                        continue;
                                    runtime.Invoke(setPos, store, {entry, &markPosition});
                                } catch (...) {}
                            }
                        }
                    }
                    if (auto* hud = HudManager(runtime)) {
                        if (const auto* trigger = runtime.TryMethod(
                                runtime.Api().v1.il2cpp_object_get_class(hud),
                                "TriggerHud", "System.Boolean"))
                            runtime.Invoke(trigger, hud);
                    }
                }
            } catch (...) {}
        }
        c.nextScan = now + std::chrono::milliseconds(
            static_cast<int>(std::lround(std::clamp(settings.interval, 0.2f, 5.f) * 1000.f)));
        native_aura::Options options;
        options.radius = 200.f;
        options.targets = 4096; // no per-pass target cap
        options.maxHits = 256;  // per-target safety cap; the loop runs until dead
        const auto keepHpPercent = std::clamp(
            static_cast<std::int32_t>(std::lround(settings.keepPercent * 100.f)), 1, 10000);
        options.avoidMimics = settings.avoidMimics != 0;
        options.scanAll = true; // this plugin is whole-map by design
        options.includeBoss = settings.includeBoss != 0;
        // The kill pass must not drop the HP locks the rare pass holds.
        options.holdLocks = true;
        if (settings.keepRare == 0 && c.rareLocks) {
            c.aura.Stop(*api);
            c.rareLocks = false;
        }
        bool specialNearby = false;
        if (settings.keepRare != 0) {
            std::scoped_lock guard(c.markerLock);
            for (const auto& special : c.mapSpecials) {
                if (special.specialType > 0 && special.distance <= 300.f) {
                    specialNearby = true;
                    break;
                }
            }
        }
        native_aura::Result killed;
        if (specialNearby) {
            if (c.rareLocks) {
                c.aura.Stop(*api);
                c.rareLocks = false;
            }
            if (!c.nearSkipLogged) {
                c.nearSkipLogged = true;
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    c.text.Text("log.kill_skip",
                        "Kill pass skipped: special Kibo nearby"));
            }
        } else {
            c.nearSkipLogged = false;
            killed = c.aura.Pass(*api, options);
        }
        std::uint64_t killedCount = killed.kills;
        c.kills.fetch_add(killed.kills, std::memory_order_relaxed);
        if (!killed.error.empty()) ReportError(c, killed.error);
        std::uint64_t weakenedCount{};
        std::vector<Marker> markers;
        if (settings.keepRare != 0 && !specialNearby) {
            options.maxHits = 256;
            options.includeShiny = true;
            options.includeColorful = true;
            options.keepHp = true;
            options.rareOnly = true;
            options.keepPercent = keepHpPercent;
            options.speciesKeepPercent = keepHpPercent;
            auto rare = c.aura.Pass(*api, options);
            weakenedCount = rare.weakened;
            c.weakened.fetch_add(rare.weakened, std::memory_order_relaxed);
            c.rareFound.fetch_add(rare.rareFound, std::memory_order_relaxed);
            c.rareLost.fetch_add(rare.rareLost, std::memory_order_relaxed);
            if (!rare.error.empty()) ReportError(c, rare.error);
            for (const auto& name : rare.protectedNames) {
                if (name.empty()) continue;
                bool added = false;
                { std::scoped_lock guard(c.specialLock); added = c.specials.insert(name).second; }
                if (!added) continue;
                const std::string_view args[]{name};
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    c.text.Format("log.special", "Protected special Kibo (not killed): {0}", args));
            }
            for (const auto& sighting : rare.sightings) {
                Marker marker;
                marker.id = sighting.id;
                marker.name = sighting.name;
                marker.position[0] = sighting.x;
                marker.position[1] = sighting.y;
                marker.position[2] = sighting.z;
                marker.distance = sighting.distance;
                marker.species = sighting.species;
                markers.push_back(std::move(marker));
            }
            if (rare.weakened != 0 || rare.rareFound != 0) c.rareLocks = true;
        }
        {
            std::stable_sort(markers.begin(), markers.end(),
                [](const Marker& a, const Marker& b) { return a.distance < b.distance; });
            if (markers.size() > 16) markers.resize(16);
            std::scoped_lock guard(c.markerLock);
            c.markers = std::move(markers);
        }
        if (killedCount != 0 || weakenedCount != 0) {
            const std::string killedText = std::to_string(killedCount);
            const std::string weakenedText = std::to_string(weakenedCount);
            const std::string_view args[]{killedText, weakenedText};
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                c.text.Format("log.pass", "Gambler's Life: killed {0}, weakened {1}", args));
        }
        return Ok();
    } catch (const std::exception& e) {
        ReportError(c, e.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        ReportError(c, "game scan failed");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL CleanupTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api != nullptr) {
            try { c.aura.Stop(*api); }
            catch (const std::exception& e) { ReportError(c, e.what()); }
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

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.il2cpp == nullptr || c.il2cpp->with_runtime_v2 == nullptr) return;
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, Tick, &c));
    } catch (...) {}
}

void TeleportTo(Context& c, const Marker& marker) {
    if (c.teleport == nullptr || c.teleport->teleport == nullptr) return;
    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
    request.position[0] = marker.position[0];
    request.position[1] = marker.position[1];
    request.position[2] = marker.position[2];
    const auto status = c.teleport->teleport(c.teleport->user, &request);
    if (!Succeeded(status)) ReportError(c, "teleport request rejected");
}

// Box + name + distance for every protected target the last pass saw.
void DrawMarkers(Context& c, const CabbirdUiServiceV1* ui) {
    if (ui == nullptr || c.entities == nullptr || c.entities->camera == nullptr ||
        ui->draw_entity_box3d == nullptr || ui->draw_entity_label == nullptr)
        return;
    std::vector<Marker> markers;
    { std::scoped_lock guard(c.markerLock); markers = c.markers; }
    if (markers.empty()) return;
    CabbirdEspCameraV1 camera{sizeof(camera)};
    if (!Succeeded(c.entities->camera(c.entities->user, &camera))) return;
    for (const auto& marker : markers) {
        CabbirdEspEntityBoundsV1 bounds{sizeof(bounds)};
        bounds.center[0] = marker.position[0];
        bounds.center[1] = marker.position[1] + 0.9;
        bounds.center[2] = marker.position[2];
        bounds.extent[0] = 0.6;
        bounds.extent[1] = 0.9;
        bounds.extent[2] = 0.6;
        CabbirdEspBoxStyleV1 style{sizeof(style)};
        style.color_rgba = marker.species ? CABBIRD_RGBA_V1(255, 140, 0, 255)
                                          : CABBIRD_RGBA_V1(0, 220, 255, 255);
        style.thickness = 1.5f;
        static_cast<void>(ui->draw_entity_box3d(ui->user, &camera, &bounds, &style));
        const std::string label = (marker.name.empty() ? std::string("Kibo") : marker.name) + " " +
            std::to_string(static_cast<int>(std::lround(marker.distance))) + "m";
        static_cast<void>(ui->draw_entity_label(ui->user, &camera, &bounds, StringView(label),
            style.color_rgba));
    }
}

std::string DistanceText(float meters) {
    if (!(meters > 0.f)) return "--";
    char buffer[32]{};
    if (meters < 1000.f) std::snprintf(buffer, sizeof(buffer), "%.0fm", meters);
    else std::snprintf(buffer, sizeof(buffer), "%.1fkm", meters / 1000.f);
    return buffer;
}

// World-anchored icon + distance for the MapStore list, matching the shape of
// the game's own special-pet markers.
void DrawSpecialsWorld(Context& c, const CabbirdUiServiceV1* ui) {
    std::vector<MapSpecial> specials;
    { std::scoped_lock guard(c.markerLock); specials = c.mapSpecials; }
    float viewportWidth{};
    float viewportHeight{};
    if (ui->overlay_viewport_size != nullptr)
        ui->overlay_viewport_size(ui->user, &viewportWidth, &viewportHeight);
    const bool overlayOk = ui->overlay_line != nullptr && ui->overlay_text != nullptr &&
        ui->overlay_measure_text != nullptr && viewportWidth > 0.f && viewportHeight > 0.f;
    int overlayDrawn = 0;
    if (overlayOk && !c.overlayActive && c.screenWidth > 0.f && c.screenHeight > 0.f) {
        const float scaleX = viewportWidth / c.screenWidth;
        const float scaleY = viewportHeight / c.screenHeight;
        for (const auto& special : specials) {
            if (overlayDrawn >= 16) break;
            if (!special.hasScreen) continue;
            const float x = special.screen[0] * scaleX;
            const float y = special.screen[1] * scaleY;
            if (x < -60.f || y < -60.f || x > viewportWidth + 60.f || y > viewportHeight + 60.f)
                continue;
            const auto color = special.specialType > 0 ? CABBIRD_RGBA_V1(255, 120, 40, 255)
                                                       : CABBIRD_RGBA_V1(120, 200, 255, 255);
            const float halfWidth = 22.f;
            const float halfHeight = 26.f;
            ui->overlay_line(ui->user, x - halfWidth, y - halfHeight, x + halfWidth, y - halfHeight,
                color, 1.5f);
            ui->overlay_line(ui->user, x + halfWidth, y - halfHeight, x + halfWidth, y + halfHeight,
                color, 1.5f);
            ui->overlay_line(ui->user, x + halfWidth, y + halfHeight, x - halfWidth, y + halfHeight,
                color, 1.5f);
            ui->overlay_line(ui->user, x - halfWidth, y + halfHeight, x - halfWidth, y - halfHeight,
                color, 1.5f);
            const std::string text = special.label + "  " + DistanceText(special.distance);
            float textWidth{};
            float textHeight{};
            ui->overlay_measure_text(ui->user, StringView(text), 16.f, &textWidth, &textHeight);
            ui->overlay_text(ui->user, x - textWidth * 0.5f, y - halfHeight - textHeight - 2.f,
                StringView(text), color, 16.f);
            ++overlayDrawn;
        }
    }
    const bool servicesOk = ui->draw_entity_label != nullptr && ui->draw_entity_box3d != nullptr &&
        c.entities != nullptr && c.entities->camera != nullptr;
    CabbirdEspCameraV1 camera{sizeof(camera)};
    CabbirdStatusV1 cameraStatus{};
    if (servicesOk) cameraStatus = c.entities->camera(c.entities->user, &camera);
    int boxCode = -1;
    int labelCode = -1;
    int shown = 0;
    if (servicesOk && Succeeded(cameraStatus)) {
        for (const auto& special : specials) {
            if (shown >= 12) break;
            if (std::fabs(special.position[0]) + std::fabs(special.position[1]) +
                std::fabs(special.position[2]) < 0.001)
                continue;
            CabbirdEspEntityBoundsV1 bounds{sizeof(bounds)};
            bounds.center[0] = special.position[0];
            bounds.center[1] = special.position[1] + 1.1;
            bounds.center[2] = special.position[2];
            bounds.extent[0] = 0.25;
            bounds.extent[1] = 0.25;
            bounds.extent[2] = 0.25;
            CabbirdEspBoxStyleV1 style{sizeof(style)};
            style.color_rgba = special.specialType > 0 ? CABBIRD_RGBA_V1(255, 120, 40, 255)
                                                       : CABBIRD_RGBA_V1(120, 200, 255, 255);
            style.thickness = 1.2f;
            const int box = ui->draw_entity_box3d(ui->user, &camera, &bounds, &style);
            const std::string text = special.label + "  " + DistanceText(special.distance);
            const int label = ui->draw_entity_label(ui->user, &camera, &bounds,
                StringView(text), style.color_rgba);
            if (shown == 0) {
                boxCode = box;
                labelCode = label;
            }
            ++shown;
        }
    }
    if (!c.drawProbed) {
        c.drawProbed = true;
        const std::string text = "draw diag: entries=" + std::to_string(specials.size()) +
            " ui=" + (servicesOk ? "1" : "0") +
            " cameraStatus=" + std::to_string(cameraStatus.code) +
            " shown=" + std::to_string(shown) +
            " overlay=" + std::to_string(overlayDrawn) +
            " viewport=" + std::to_string(static_cast<int>(viewportWidth)) + "x" +
            std::to_string(static_cast<int>(viewportHeight)) +
            " box=" + std::to_string(boxCode) +
            " label=" + std::to_string(labelCode);
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, text);
    }
    const auto now = Clock::now();
    if (now >= c.nextDrawLog) {
        c.nextDrawLog = now + std::chrono::seconds(10);
        const std::string text = "draw tick: entries=" + std::to_string(specials.size()) +
            " overlay=" + std::to_string(overlayDrawn) +
            " viewport=" + std::to_string(static_cast<int>(viewportWidth)) + "x" +
            std::to_string(static_cast<int>(viewportHeight));
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, text);
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (ui == nullptr) return;
        DrawMarkers(c, ui);
        DrawSpecialsWorld(c, ui);
        if (c.windows == nullptr || c.window.id == 0) return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End { Context& c; ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) return;
        Settings settings;
        { std::scoped_lock guard(c.lock); settings = c.settings; }
        const Settings before = settings;
        const auto checkbox = [&](const char* key, const char* english, int& value) {
            c.ui->checkbox(c.ui->user, StringView(c.text.Text(key, english)), &value);
        };
        checkbox("settings.enabled", "Enable", settings.enabled);
        c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.interval", "Interval (s)")),
            &settings.interval, 0.2f, 5.f);
        double keepPercent = settings.keepPercent;
        c.ui->input_double(c.ui->user, StringView(c.text.Text("settings.keep_percent", "Keep HP (%)")),
            &keepPercent, 0.1, 1.0);
        settings.keepPercent = static_cast<float>(std::clamp(keepPercent, 0.1, 50.0));
        c.ui->separator(c.ui->user);
        checkbox("settings.capture_cd", "No capture cooldown", settings.captureNoCooldown);
        checkbox("settings.keep_rare", "Keep shiny/variant alive", settings.keepRare);
        checkbox("settings.map_scan", "Beyond-view map scan (MapStore)", settings.mapScan);
        checkbox("settings.api_probe", "Experimental: dump map APIs (diagnostic)", settings.apiProbe);
        checkbox("settings.refresh_probe", "Experimental: force map object refresh", settings.refreshProbe);
        checkbox("settings.hud_probe", "Experimental: HUD marker test", settings.hudProbe);
        checkbox("settings.native_probe", "Experimental: native HUD icon", settings.nativeProbe);
        checkbox("settings.include_boss", "Include bosses", settings.includeBoss);
        checkbox("settings.avoid_mimics", "Skip mimics", settings.avoidMimics);
        c.ui->separator(c.ui->user);
        const std::string killsText = std::to_string(c.kills.load(std::memory_order_relaxed));
        const std::string weakenedText = std::to_string(c.weakened.load(std::memory_order_relaxed));
        const std::string rareText = std::to_string(c.rareFound.load(std::memory_order_relaxed));
        const std::string_view stats[]{killsText, weakenedText, rareText};
        c.ui->text(c.ui->user,
            StringView(c.text.Format("stats.summary", "Kills {0} | Weakened {1} | Rares {2}", stats)));
        std::string protectedList;
        {
            std::scoped_lock guard(c.specialLock);
            std::size_t index{};
            for (const auto& name : c.specials) {
                if (index++ != 0) protectedList += ", ";
                protectedList += name;
                if (index == 8) { protectedList += ", ..."; break; }
            }
        }
        if (!protectedList.empty()) {
            const std::string_view names[]{protectedList};
            c.ui->text(c.ui->user,
                StringView(c.text.Format("stats.specials", "Protected: {0}", names)));
        }
        if (c.teleport != nullptr && c.teleport->teleport != nullptr) {
            std::vector<Marker> markers;
            { std::scoped_lock guard(c.markerLock); markers = c.markers; }
            std::size_t shown{};
            for (const auto& marker : markers) {
                if (shown++ >= 8) break;
                const std::string name = marker.name.empty()
                    ? c.text.Text("markers.unnamed", "Kibo") : marker.name;
                const std::string distanceText = std::to_string(
                    static_cast<int>(std::lround(marker.distance)));
                const std::string_view args[]{name, distanceText};
                std::string label = c.text.Format("markers.teleport", "Teleport to {0} ({1} m)", args);
                label += "###tp" + std::to_string(marker.id);
                if (c.ui->button(c.ui->user, StringView(label), 0, 0) != 0)
                    TeleportTo(c, marker);
            }
        }
        if (c.teleport != nullptr && c.teleport->teleport != nullptr) {
            std::vector<MapSpecial> specials;
            { std::scoped_lock guard(c.markerLock); specials = c.mapSpecials; }
            std::size_t shown{};
            for (const auto& special : specials) {
                if (shown++ >= 8) break;
                if (std::fabs(special.position[0]) + std::fabs(special.position[1]) +
                    std::fabs(special.position[2]) < 0.001)
                    continue;
                const std::string distanceText = DistanceText(special.distance);
                const std::string_view args[]{special.label, distanceText};
                std::string label = c.text.Format("markers.teleport_special",
                    "Teleport: {0} ({1})", args);
                label += "###ms" + std::to_string(shown);
                Marker marker;
                marker.name = special.label;
                marker.position[0] = special.position[0];
                marker.position[1] = special.position[1];
                marker.position[2] = special.position[2];
                marker.distance = special.distance;
                if (c.ui->button(c.ui->user, StringView(label), 0, 0) != 0)
                    TeleportTo(c, marker);
            }
        }
        if (!c.auraError.empty()) c.ui->text(c.ui->user, StringView(c.text.Text("stats.unavailable",
            "Aura configuration is unavailable; check the log")));
        if (before == settings) return;
        { std::scoped_lock guard(c.lock); c.settings = settings; }
        if (!c.config.Queue(Json(settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                c.text.Text("log.save", "Gambler's Life settings could not be saved"));
    } catch (...) {}
}

void CABBIRD_CALL OverlayDraw(void* user, const CabbirdUnityOverlayFrameV1* frame) noexcept {
    auto* c = static_cast<Context*>(user);
    if (c == nullptr || frame == nullptr || frame->draw_line == nullptr ||
        frame->draw_text == nullptr)
        return;
    try {
        std::unique_lock<std::mutex> guard(c->overlayLock, std::try_to_lock);
        if (!guard.owns_lock()) return;
        const float viewportWidth = static_cast<float>(frame->viewport_width);
        const float viewportHeight = static_cast<float>(frame->viewport_height);
        if (viewportWidth <= 0.f || viewportHeight <= 0.f ||
            c->overlayScreenW <= 0.f || c->overlayScreenH <= 0.f)
            return;
        const float scaleX = viewportWidth / c->overlayScreenW;
        const float scaleY = viewportHeight / c->overlayScreenH;
        for (int index = 0; index < c->overlayCount; ++index) {
            const auto& mark = c->overlayMarks[index];
            const float x = mark.x * scaleX;
            const float y = mark.y * scaleY;
            if (x < -80.f || y < -80.f || x > viewportWidth + 80.f || y > viewportHeight + 80.f)
                continue;
            const float halfWidth = 22.f;
            const float halfHeight = 26.f;
            frame->draw_line(frame->user, x - halfWidth, y - halfHeight, x + halfWidth,
                y - halfHeight, mark.color, 1.5f);
            frame->draw_line(frame->user, x + halfWidth, y - halfHeight, x + halfWidth,
                y + halfHeight, mark.color, 1.5f);
            frame->draw_line(frame->user, x + halfWidth, y + halfHeight, x - halfWidth,
                y + halfHeight, mark.color, 1.5f);
            frame->draw_line(frame->user, x - halfWidth, y + halfHeight, x - halfWidth,
                y - halfHeight, mark.color, 1.5f);
            float textWidth{};
            float textHeight{};
            if (frame->measure_text != nullptr)
                frame->measure_text(frame->user, StringView(mark.text), 1.0f, &textWidth,
                    &textHeight);
            frame->draw_text(frame->user, StringView(mark.text), x - textWidth * 0.5f,
                y - halfHeight - textHeight - 2.f, mark.color, 1.0f);
        }
    } catch (...) {}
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
        context->entities = Host(host).Query<CabbirdUnityEntitiesServiceV1>(
            CABBIRD_UNITY_ENTITIES_SERVICE_V1_ID).get();
        context->teleport = Host(host).Query<CabbirdUnityPlayerTeleportServiceV1>(
            CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID).get();
        context->overlay = Host(host).Query<CabbirdUnityOverlayServiceV1>(
            CABBIRD_UNITY_OVERLAY_SERVICE_V1_ID).get();
        if (context->core == nullptr || context->core->log == nullptr ||
            context->ui == nullptr || context->ui->checkbox == nullptr ||
            context->ui->slider_float == nullptr || context->ui->input_uint32 == nullptr ||
            context->ui->separator == nullptr || context->ui->text == nullptr ||
            context->windows == nullptr || context->windows->register_window == nullptr ||
            context->windows->release_window == nullptr || context->windows->begin == nullptr ||
            context->windows->end == nullptr || context->il2cpp == nullptr ||
            context->il2cpp->with_runtime_v2 == nullptr || context->lifecycle == nullptr ||
            context->lifecycle->register_stop_cleanup == nullptr ||
            context->lifecycle->unregister_stop_cleanup == nullptr)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = context->config.Bind(host, "gamblers-life-settings", Schema());
        if (!Succeeded(status)) return status;
        if (auto saved = context->config.Read()) {
            try {
                const auto loaded = saved->get<Settings>();
                if (Valid(loaded)) context->settings = loaded;
            } catch (...) {}
        }
        if (const auto ids = LoadAuraIds(host)) {
            try {
                context->aura.Configure({ids->element, ids->formula, 0, 0, ids->rarePetRarity});
                context->aura.ProtectPets(ids->protectedPets);
            } catch (const std::exception& e) {
                context->auraError = e.what();
            }
        } else {
            context->auraError = "profile/compatibility.profile.json is unavailable";
        }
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
        const auto title = c.text.Text("window.title", "Gambler's Life");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("gamblers-life");
        spec.title = StringView(title);
        spec.initial_width = 440;
        spec.initial_height = 540;
        spec.minimum_width = 100;
        spec.minimum_height = 100;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.running.store(true, std::memory_order_release);
        if (c.overlay != nullptr && c.overlay->subscribe != nullptr) {
            const auto subscribed = c.overlay->subscribe(c.overlay->user, OverlayDraw, &c,
                &c.overlayHandle);
            c.overlayActive = Succeeded(subscribed);
            if (!c.overlayActive)
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    c.text.Text("log.overlay", "Native overlay subscription failed"));
        }
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.running.store(false, std::memory_order_release);
        if (c.overlay != nullptr && c.overlay->unsubscribe != nullptr && c.overlayHandle.id != 0) {
            const auto status = c.overlay->unsubscribe(c.overlay->user, c.overlayHandle);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) {
                c.overlayHandle = {};
                c.overlayActive = false;
            }
        }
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

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (descriptor == nullptr || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("research.gamblers-life"), StringView("Gambler's Life"),
        StringView("AzurPromiliaFree"), StringView("2.14.2"), Load, Start, Stop, Unload, Update, Draw};
    return {CABBIRD_STATUS_V1_OK, 0, {}};
}
