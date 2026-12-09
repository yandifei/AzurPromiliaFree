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
    int apiProbe{}, refreshProbe{}, hudProbe{}, syncProbe{}, injectProbe{};
    int hudRangeOn{};
    float hudRange{2000.f};
    float interval{1.f};
    // HP floor kept on protected targets, in percent of their maximum HP.
    float keepPercent{1.f};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, enabled, captureNoCooldown, keepRare,
    includeBoss, avoidMimics, mapScan, apiProbe, refreshProbe, hudProbe, syncProbe, injectProbe,
    hudRangeOn, hudRange, interval, keepPercent)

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
        {"syncProbe", Toggle()},
        {"injectProbe", Toggle()},
        {"hudRangeOn", Toggle()},
        {"hudRange", Number(100, 5000)},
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
        (s.hudProbe == 0 || s.hudProbe == 1) && (s.syncProbe == 0 || s.syncProbe == 1) &&
        (s.injectProbe == 0 || s.injectProbe == 1) &&
        (s.hudRangeOn == 0 || s.hudRangeOn == 1) &&
        std::isfinite(s.hudRange) && s.hudRange >= 100 && s.hudRange <= 5000 &&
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

Object* SpecialListOf(Runtime& runtime, Object* store, std::int32_t* count,
                      std::string* source);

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
    double position[3]{};
    float distance{};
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
bool ScanMapSpecials(Runtime& runtime, std::vector<MapSpecial>& out, std::string& error,
                     std::string* source = nullptr) {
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
    std::int32_t count{};
    Object* list = nullptr;
    if (runtime.TryField(api.v1.il2cpp_object_get_class(store), "m_specialPets", "@ref")) {
        list = runtime.Ref(store, "m_specialPets", "@ref");
        if (list != nullptr && source != nullptr) *source = "m_specialPets";
    }
    if (list == nullptr &&
        runtime.TryField(api.v1.il2cpp_object_get_class(store), "m_specialPets_sunc", "@ref")) {
        list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
        if (list != nullptr && source != nullptr) *source = "m_specialPets_sunc";
    }
    if (list == nullptr) { error = "MapStore.m_specialPets is null"; return false; }
    auto* listClass = api.v1.il2cpp_object_get_class(list);
    count = runtime.Value<std::int32_t>(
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
    int posFail{};
    int posNull{};
    int posConvFail{};
    std::string convError;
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
            if (objectId > 0 && !seen.insert(objectId).second) continue;
            MapSpecial special;
            special.petId = petId;
            special.specialType = specialType;
            if (specialType > 0) {
                special.label = SpecialLabel(petId, specialType);
            } else if (petId == 500220 || petId == 500313) {
                special.label = SpecialLabel(petId, 0);
            } else {
                special.label = "奇波";
            }
            Vec3f position{};
            bool havePosition = false;
            if (createPos != nullptr && objectId > 0) {
                std::int32_t id = objectId;
                havePosition = runtime.Value<bool>(
                    runtime.Invoke(createPos, mapMgr, {&id, &position}));
            }
            if (!havePosition) {
                if (const auto* getPos = runtime.TryMethod(entryClass, "get_pos",
                        "Protocal.Cs.Position")) {
                    if (auto* pos = runtime.Invoke(getPos, entry)) {
                        if (const auto* toClient = runtime.TryMethod("ProtoHelper",
                                "ToClientPos", "UnityEngine.Vector3",
                                {"Protocal.Cs.Position"}, true)) {
                            try {
                                auto* boxed = runtime.Invoke(toClient, nullptr, {pos});
                                if (boxed != nullptr) {
                                    Vec3f converted{};
                                    std::memcpy(&converted,
                                        runtime.Payload(boxed, sizeof(Vec3f)),
                                        sizeof(Vec3f));
                                    position = converted;
                                    havePosition = true;
                                }
                            } catch (const std::exception& e) {
                                ++posConvFail;
                                if (convError.empty()) convError = e.what();
                            } catch (...) {
                                ++posConvFail;
                                if (convError.empty()) convError = "unknown";
                            }
                        } else {
                            ++posConvFail;
                        }
                    } else {
                        ++posNull;
                    }
                } else {
                    ++posNull;
                }
            }
            if (!havePosition) { ++posFail; continue; }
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
    if (out.empty() && count > 0) {
        error = "special entries filtered: raw=" + std::to_string(count) +
            " posFail=" + std::to_string(posFail) +
            " null=" + std::to_string(posNull) +
            " conv=" + std::to_string(posConvFail) +
            " convErr=" + (convError.empty() ? "none" : convError);
        return false;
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
void ProbeInjectApi(Runtime& runtime, std::vector<std::string>& lines);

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
    ProbeInjectApi(runtime, lines);
    return lines;
}

void ProbeReflection(Runtime& runtime, const char* typeName, std::vector<std::string>& lines) {
    try {
        auto* typeObj = runtime.SystemType(runtime.Class(typeName));
        auto* typeClass = runtime.Class("System.Type");
        const auto* getFields = runtime.TryMethod(typeClass, "GetFields",
            "System.Reflection.FieldInfo[]", {});
        if (getFields != nullptr) {
            auto* fields = runtime.Invoke(getFields, typeObj);
            const auto count = runtime.Api().v1.il2cpp_array_length(fields);
            const auto* getName = runtime.TryMethod("System.Reflection.MemberInfo", "get_Name",
                "System.String", {});
            if (getName != nullptr) {
                for (std::uint32_t index = 0; index < count; ++index) {
                    try {
                        auto* field = runtime.ArrayGet(fields, index);
                        const auto name = runtime.View().ReadString(
                            runtime.Invoke(getName, field)).value_or(std::string{});
                        lines.push_back(std::string("field ") + typeName + "." + name);
                    } catch (...) {}
                }
            }
        }
        const auto* getMethods = runtime.TryMethod(typeClass, "GetMethods",
            "System.Reflection.MethodInfo[]", {});
        if (getMethods != nullptr) {
            auto* methods = runtime.Invoke(getMethods, typeObj);
            const auto count = runtime.Api().v1.il2cpp_array_length(methods);
            const auto* getName = runtime.TryMethod("System.Reflection.MemberInfo", "get_Name",
                "System.String", {});
            if (getName != nullptr) {
                for (std::uint32_t index = 0; index < count; ++index) {
                    try {
                        auto* method = runtime.ArrayGet(methods, index);
                        const auto name = runtime.View().ReadString(
                            runtime.Invoke(getName, method)).value_or(std::string{});
                        lines.push_back(std::string("method ") + typeName + "." + name);
                    } catch (...) {}
                }
            }
        }
    } catch (...) {
        lines.push_back(std::string("reflect ") + typeName + " failed");
    }
}

void ProbeInjectApi(Runtime& runtime, std::vector<std::string>& lines) {
    try {
        auto* cls = runtime.Class("Azur.Gameplay.Core.VarList");
        const auto& api = runtime.Api();
        void* iterator{};
        while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iterator)) {
            const char* name = api.v1.il2cpp_method_get_name(method);
            if (name == nullptr) continue;
            std::string line = std::string("varlist ") + name + "/" +
                std::to_string(api.v1.il2cpp_method_get_param_count(method));
            lines.push_back(std::move(line));
        }
    } catch (...) {
        lines.push_back("varlist unavailable");
    }
    for (const auto* name : {"SpecialMonsterDataAdd", "SpecialMonsterAdd",
             "AddSpecialMonster", "SpecialMonsterUpdate", "SpecialMonsterRemove",
             "SpecialMonsterDataRemove", "SpecialMonsterRefresh"}) {
        try {
            const auto value = runtime.Enum("Azur.Gameplay.GameEvent.EWorldEvent", name);
            lines.push_back(std::string("eworld ") + name + "=" + std::to_string(value));
        } catch (...) {
            lines.push_back(std::string("eworld ") + name + " missing");
        }
    }
    ProbeReflection(runtime, "Azur.Gameplay.GameEvent.EWorldEvent", lines);
    ProbeReflection(runtime, "Azur.Gameplay.Core.VarList", lines);
    try {
        auto* helper = runtime.Class("ProtoHelper");
        if (const auto* toClient = runtime.TryMethod(helper, "ToClientPos",
                "UnityEngine.Vector3", {"Protocal.Cs.Position"}, true))
            lines.push_back("protohelper ToClientPos found");
        else
            lines.push_back("protohelper ToClientPos missing");
        if (runtime.TryMethod(helper, "ToServerPos", "Protocal.Cs.Position",
                {"UnityEngine.Vector3"}, true))
            lines.push_back("protohelper ToServerPos found");
        else
            lines.push_back("protohelper ToServerPos missing");
    } catch (...) {
        lines.push_back("protohelper unavailable");
    }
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
        {"Lens.Gameplay.Modules.Azur.EnemyGroupManager", "ServerAddUnit"}};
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

Object* SpecialListOf(Runtime& runtime, Object* store, std::int32_t* count,
                      std::string* source) {
    if (count != nullptr) *count = 0;
    if (store == nullptr) return nullptr;
    auto* storeClass = runtime.Api().v1.il2cpp_object_get_class(store);
    for (const auto* fieldName : {"m_specialPets", "m_specialPets_sunc"}) {
        if (!runtime.TryField(storeClass, fieldName, "@ref")) continue;
        auto* list = runtime.Ref(store, fieldName, "@ref");
        if (list == nullptr) continue;
        auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
        const auto value = runtime.Value<std::int32_t>(
            runtime.Invoke(runtime.Method(listClass, "get_Count", "System.Int32"), list));
        if (value > 0) {
            if (count != nullptr) *count = value;
            if (source != nullptr) *source = fieldName;
            return list;
        }
    }
    if (const auto* get = runtime.TryMethod(storeClass, "get_specialMonsters", "@ref")) {
        if (auto* value = runtime.Invoke(get, store)) {
            auto* listClass = runtime.Api().v1.il2cpp_object_get_class(value);
            if (const auto* countMethod = runtime.TryMethod(listClass, "get_Count",
                    "System.Int32")) {
                const auto size = runtime.Value<std::int32_t>(
                    runtime.Invoke(countMethod, value));
                if (size > 0) {
                    if (count != nullptr) *count = size;
                    if (source != nullptr) *source = "get_specialMonsters";
                    return value;
                }
            }
        }
    }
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

// Client-side fallback: enumerate the map's spawn objects and their positions,
// so markers do not depend on the server having pushed MapStore.m_specialPets.
bool ScanMapObjects(Runtime& runtime, std::vector<MapSpecial>& out, std::string& error) {
    out.clear();
    auto* world = AzurWorldInstance(runtime);
    auto* map = SceneMapService(runtime);
    auto* mapMgr = MapManager(runtime);
    if (map == nullptr) {
        error = "map obj scan: MapService null";
        return false;
    }
    if (mapMgr == nullptr) {
        error = "map obj scan: WorldMapMgr null";
        return false;
    }
    std::int32_t mapId = WorldId(runtime, world);
    auto* mapClass = runtime.Api().v1.il2cpp_object_get_class(map);
    if (const auto* prepared = runtime.TryMethod(mapClass, "get_IsScenePrepared",
            "System.Boolean")) {
        if (!runtime.Value<bool>(runtime.Invoke(prepared, map))) {
            error = "map obj scan: scene not prepared";
            return false;
        }
    }
    auto* typeClass = runtime.Class("Lens.Gameplay.Modules.Azur.EWorldObjectType");
    const auto* createPos = runtime.TryMethod(runtime.Api().v1.il2cpp_object_get_class(mapMgr),
        "GetWorldMapCreatePos", "System.Boolean", {"System.Int32", "UnityEngine.Vector3&"});
    if (createPos == nullptr) {
        error = "GetWorldMapCreatePos unavailable";
        return false;
    }
    float origin[3]{};
    const bool hasOrigin = PlayerPosition(runtime, origin);
    std::int32_t total{};
    int nullLists = 0;
    const auto appendList = [&](Object* list) -> int {
        if (list == nullptr) { ++nullLists; return 0; }
        int added = 0;
        auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
        const auto count = runtime.Value<std::int32_t>(runtime.Invoke(
            runtime.Method(listClass, "get_Count", "System.Int32"), list));
        const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref", {"System.Int32"});
        if (item == nullptr) return 0;
        for (std::int32_t index = 0; index < count && total < 64; ++index) {
            try {
                auto* boxed = runtime.Invoke(item, list, {&index});
                const auto objectId = runtime.Value<std::int32_t>(boxed);
                if (objectId <= 0) continue;
                std::int32_t objectKey = objectId;
                Vec3f position{};
                if (!runtime.Value<bool>(runtime.Invoke(createPos, mapMgr,
                        {&objectKey, &position})))
                    continue;
                MapSpecial special;
                special.position[0] = position.x;
                special.position[1] = position.y;
                special.position[2] = position.z;
                if (hasOrigin) {
                    const double dx = position.x - origin[0];
                    const double dy = position.y - origin[1];
                    const double dz = position.z - origin[2];
                    special.distance = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
                }
                special.label = "敌群 " + std::to_string(objectId);
                out.push_back(std::move(special));
                ++total;
                ++added;
            } catch (...) {}
        }
        return added;
    };
    int staticAdded = 0;
    int rebornAdded = 0;
    for (const auto* name : {"FixedEnemies", "RandomEnemies"}) {
        auto* field = runtime.TryField(typeClass, name,
            "Lens.Gameplay.Modules.Azur.EWorldObjectType", true);
        if (field == nullptr) continue;
        auto type = runtime.Static<std::int32_t>(field);
        staticAdded += appendList(runtime.Invoke(runtime.Method(mapClass, "GetObjectsIdByType",
            "System.Collections.Generic.List<System.Int32>",
            {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"}), map,
            {&mapId, &type}));
        rebornAdded += appendList(runtime.Invoke(runtime.Method(mapClass,
            "GetObjectsIdByTypeFromRebornPos",
            "System.Collections.Generic.List<System.Int32>",
            {"Lens.Gameplay.Modules.Azur.EWorldObjectType"}), map, {&type}));
    }
    if (out.empty()) {
        error = "map obj scan: no objects (mapId=" + std::to_string(mapId) +
            " static=" + std::to_string(staticAdded) +
            " reborn=" + std::to_string(rebornAdded) +
            " null=" + std::to_string(nullLists) + ")";
        return false;
    }
    return true;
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
    CabbirdGenerationHandleV1 window{}, cleanup{};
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
    bool respawnRan{};
    bool respawnLocked{};
    bool syncRan{};
    bool syncLocked{};
    bool injectRan{};
    bool injectWaitLogged{};
    bool injectPosLogged{};
    bool demoDone{};
    int lastSpecialCount{-1};
    bool hudRangeApplied{};
    float hudOuterOriginal{};
    float hudHudOriginal{};
    Clock::time_point nextMapScan{};
    Clock::time_point nextScan{}, nextCapture{}, nextCaptureLog{}, nextRefreshProbe{}, nextHudProbe{};
    Clock::time_point nextStatsLog{};
    Clock::time_point nextObjectScan{};
    Clock::time_point nextDrawLog{};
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

// Same technique the known working "Special Kibo Markers" plugin uses: the
// native special-monster HUD culls by these squared distances, so raising them
// makes the game render its own blue Kibo icons from far away. No fabrication.
void ApplyHudRange(Runtime& runtime, Context& c) {
    auto* hud = HudManager(runtime);
    if (hud == nullptr) return;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(hud);
    const auto meters = std::clamp(c.settings.hudRange, 100.f, 5000.f);
    const float squared = meters * meters;
    bool any = false;
    if (runtime.TryField(klass, "m_MainScreenOuterDistanceSqr", "System.Single")) {
        c.hudOuterOriginal =
            runtime.Read<float>(hud, "m_MainScreenOuterDistanceSqr", "System.Single");
        runtime.Set<float>(hud, "m_MainScreenOuterDistanceSqr", "System.Single", squared);
        any = true;
    }
    if (runtime.TryField(klass, "m_MainScreenHudDistanceSqr", "System.Single")) {
        c.hudHudOriginal =
            runtime.Read<float>(hud, "m_MainScreenHudDistanceSqr", "System.Single");
        runtime.Set<float>(hud, "m_MainScreenHudDistanceSqr", "System.Single", squared);
        any = true;
    }
    if (any) {
        c.hudRangeApplied = true;
        const std::string metersText = std::to_string(static_cast<int>(meters));
        const std::string_view args[]{metersText};
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            c.text.Format("log.hud_range", "HUD range: {0} m", args));
    }
}

void RestoreHudRange(Runtime& runtime, Context& c) {
    if (!c.hudRangeApplied) return;
    auto* hud = HudManager(runtime);
    if (hud == nullptr) return;
    auto* klass = runtime.Api().v1.il2cpp_object_get_class(hud);
    try {
        if (runtime.TryField(klass, "m_MainScreenOuterDistanceSqr", "System.Single"))
            runtime.Set<float>(hud, "m_MainScreenOuterDistanceSqr", "System.Single",
                c.hudOuterOriginal);
        if (runtime.TryField(klass, "m_MainScreenHudDistanceSqr", "System.Single"))
            runtime.Set<float>(hud, "m_MainScreenHudDistanceSqr", "System.Single",
                c.hudHudOriginal);
    } catch (...) {}
    c.hudRangeApplied = false;
}

void EnsureDemoMarker(Runtime& runtime, Context& c, const float player[3]) {
    auto* store = MapStoreObject(runtime);
    auto* list = store ? runtime.Ref(store, "m_specialPets", "@ref") : nullptr;
    if (list == nullptr && store != nullptr)
        list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
    if (store == nullptr || list == nullptr) return;
    auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
    const auto count = [&]() {
        return runtime.Value<std::int32_t>(runtime.Invoke(
            runtime.Method(listClass, "get_Count", "System.Int32"), list));
    };
    const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref", {"System.Int32"});
    const auto* removeAt = runtime.TryMethod(listClass, "RemoveAt", "System.Void",
        {"System.Int32"});
    const auto* toClient = runtime.TryMethod("ProtoHelper", "ToClientPos",
        "UnityEngine.Vector3", {"Protocal.Cs.Position"}, true);
    // Drop stale test entries near the world origin (objId=0).
    for (std::int32_t index = count() - 1; index >= 0; --index) {
        auto* entry = item ? runtime.Invoke(item, list, {&index}) : nullptr;
        if (entry == nullptr) continue;
        auto* entryClass = runtime.Api().v1.il2cpp_object_get_class(entry);
        const auto* getObj = runtime.TryMethod(entryClass, "get_objId", "@value");
        if (getObj == nullptr) continue;
        const auto objectId = runtime.Value<std::int32_t>(runtime.Invoke(getObj, entry));
        if (objectId > 0) continue;
        bool nearOrigin = true;
        if (const auto* getPos = runtime.TryMethod(entryClass, "get_pos",
                "Protocal.Cs.Position")) {
            auto* position = runtime.Invoke(getPos, entry);
            if (position != nullptr && toClient != nullptr) {
                auto* boxed = runtime.Invoke(toClient, nullptr, {position});
                if (boxed != nullptr) {
                    Vec3f converted{};
                    std::memcpy(&converted, runtime.Payload(boxed, sizeof(Vec3f)),
                        sizeof(Vec3f));
                    nearOrigin = std::fabs(converted.x) + std::fabs(converted.y) +
                        std::fabs(converted.z) < 100.f;
                }
            }
        }
        if (nearOrigin && removeAt != nullptr) runtime.Invoke(removeAt, list, {&index});
    }
    const auto before = count();
    auto* entry = runtime.New("Protocal.Cs.WorldSpecialMonster");
    auto* entryClass = runtime.Api().v1.il2cpp_object_get_class(entry);
    const auto setInt = [&](const char* name, std::int32_t value) {
        if (const auto* method = runtime.TryMethod(entryClass, name, "System.Void",
                {"System.Int32"}))
            runtime.Invoke(method, entry, {&value});
    };
    const auto mapId = WorldId(runtime, AzurWorldInstance(runtime));
    setInt("set_mapId", mapId);
    setInt("set_petId", 500220);
    setInt("set_specialType", 1);
    setInt("set_objId", 0);
    setInt("set_groupId", 0);
    setInt("set_index", 0);
    Vec3f position{player[0] + 5.f, player[1] + 1.f, player[2]};
    if (const auto* toServer = runtime.TryMethod("ProtoHelper", "ToServerPos",
            "Protocal.Cs.Position", {"UnityEngine.Vector3"}, true)) {
        if (auto* serverPos = runtime.Invoke(toServer, nullptr, {&position})) {
            if (const auto* setPosField = runtime.TryMethod(entryClass, "set_pos",
                    "System.Void", {"Protocal.Cs.Position"}))
                runtime.Invoke(setPosField, entry, {serverPos});
        }
    }
    if (const auto* add = runtime.TryMethod(listClass, "Add", "System.Void",
            {"Protocal.Cs.WorldSpecialMonster"}))
        runtime.Invoke(add, list, {entry});
    if (const auto* setPos = runtime.TryMethod(runtime.Api().v1.il2cpp_object_get_class(store),
            "SetSpecialMonsterPos", "System.Void",
            {"Protocal.Cs.WorldSpecialMonster", "UnityEngine.Vector3"}))
        runtime.Invoke(setPos, store, {entry, &position});
    if (auto* hud = HudManager(runtime)) {
        std::int32_t event = 0;
        try {
            event = runtime.Enum("Azur.Gameplay.GameEvent.EWorldEvent",
                "OnSpecialMonsterDataAdd");
        } catch (...) {}
        auto* payload = runtime.New("Azur.Gameplay.Core.VarList");
        if (const auto* addObject = runtime.TryMethod(
                runtime.Api().v1.il2cpp_object_get_class(payload), "AddObject",
                "System.Void", {"System.Object"}))
            runtime.Invoke(addObject, payload, {entry});
        if (const auto* handler = runtime.TryMethod(
                runtime.Api().v1.il2cpp_object_get_class(hud), "OnSpecialMonsterDataAdd",
                "System.Void",
                {"Azur.Gameplay.GameEvent.EWorldEvent", "Azur.Gameplay.Core.VarList"}))
            runtime.Invoke(handler, hud, {&event, payload});
        if (const auto* trigger = runtime.TryMethod(
                runtime.Api().v1.il2cpp_object_get_class(hud), "TriggerHud",
                "System.Boolean"))
            runtime.Invoke(trigger, hud);
    }
    const std::string beforeText = std::to_string(before);
    const std::string afterText = std::to_string(count());
    const std::string xText = std::to_string(static_cast<int>(position.x));
    const std::string yText = std::to_string(static_cast<int>(position.y));
    const std::string zText = std::to_string(static_cast<int>(position.z));
    const std::string_view args[]{beforeText, afterText, xText, yText, zText};
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        c.text.Format("log.demo_marker",
            "Demo marker at ({2},{3},{4}): entries {0}->{1}", args));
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
        if (c.entities != nullptr) {
            if (c.entities->generation != nullptr)
                static_cast<void>(c.entities->generation(c.entities->user));
            if (c.entities->entity_count != nullptr)
                static_cast<void>(c.entities->entity_count(c.entities->user));
            if (c.entities->set_want_labels != nullptr)
                static_cast<void>(c.entities->set_want_labels(c.entities->user, 1));
        }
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
        if (settings.hudRangeOn != 0) {
            if (!c.hudRangeApplied) ApplyHudRange(runtime, c);
        } else if (c.hudRangeApplied) {
            RestoreHudRange(runtime, c);
        }
        if (settings.mapScan != 0 && !c.demoDone) {
            float demoPlayer[3]{};
            bool haveDemoPosition = PlayerPosition(runtime, demoPlayer) &&
                (std::fabs(demoPlayer[0]) + std::fabs(demoPlayer[1]) +
                 std::fabs(demoPlayer[2]) > 1.f);
            if (!haveDemoPosition && c.entities != nullptr &&
                c.entities->camera_position != nullptr) {
                double camera[3]{};
                if (Succeeded(c.entities->camera_position(c.entities->user, camera))) {
                    demoPlayer[0] = static_cast<float>(camera[0]);
                    demoPlayer[1] = static_cast<float>(camera[1]);
                    demoPlayer[2] = static_cast<float>(camera[2]);
                    haveDemoPosition = (std::fabs(demoPlayer[0]) +
                        std::fabs(demoPlayer[1]) + std::fabs(demoPlayer[2]) > 1.f);
                }
            }
            if (haveDemoPosition) {
                c.demoDone = true;
                EnsureDemoMarker(runtime, c, demoPlayer);
            }
        }
        if (now < c.nextScan) return Ok();
        if (settings.mapScan != 0) {
            std::vector<MapSpecial> specials;
            std::string error;
            try {
                std::string source = "none";
                if (ScanMapSpecials(runtime, specials, error, &source)) {
                    if (!specials.empty()) {
                        std::scoped_lock guard(c.markerLock);
                        c.mapSpecials = std::move(specials);
                    }
                    int count = 0;
                    {
                        std::scoped_lock guard(c.markerLock);
                        count = static_cast<int>(c.mapSpecials.size());
                    }
                    if (count != c.lastSpecialCount) {
                        c.lastSpecialCount = count;
                        const std::string countText = std::to_string(count);
                        const std::string_view args[]{countText, source};
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            c.text.Format("log.map_scan", "Beyond-view: {0} special pets ({1})",
                                args));
                        std::string sample;
                        {
                            std::scoped_lock guard(c.markerLock);
                            int shown = 0;
                            for (const auto& special : c.mapSpecials) {
                                if (shown++ >= 3) break;
                                sample += special.label + "(" +
                                    std::to_string(static_cast<int>(special.position[0])) + "," +
                                    std::to_string(static_cast<int>(special.position[1])) + "," +
                                    std::to_string(static_cast<int>(special.position[2])) + ") ";
                            }
                        }
                        if (!sample.empty()) {
                            const std::string_view sampleArgs[]{sample};
                            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                c.text.Format("log.marker_sample", "Marker sample: {0}",
                                    sampleArgs));
                        }
                    }
                } else if (!error.empty()) {
                    ReportError(c, error);
                }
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
        if (settings.refreshProbe != 0 && !c.respawnRan && !c.respawnLocked) {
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
                    if (before >= 0 && after > before + 40) {
                        c.respawnLocked = true;
                        ReportError(c,
                            "respawn probe: monster growth too high, experiment locked");
                    }
                }
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "respawn probe failed"); }
        }
        if (settings.syncProbe == 0) c.syncRan = false;
        if (settings.syncProbe != 0 && !c.syncRan && !c.syncLocked) {
            c.syncRan = true;
            try {
                const auto before = MonsterCount(runtime);
                int specialsBefore = 0;
                {
                    std::scoped_lock guard(c.markerLock);
                    specialsBefore = static_cast<int>(c.mapSpecials.size());
                }
                auto* mapMgr = MapManager(runtime);
                auto* map = SceneMapService(runtime);
                auto* world = AzurWorldInstance(runtime);
                std::int32_t mapId = WorldId(runtime, world);
                std::string detail = "map=" + std::to_string(mapId);
                if (mapMgr != nullptr) {
                    runtime.Invoke(runtime.Method(
                        runtime.Api().v1.il2cpp_object_get_class(mapMgr),
                        "RefreshAllMapObjectState", "System.Void"), mapMgr);
                    detail += " refresh-all";
                }
                if (map != nullptr) {
                    auto* typeClass =
                        runtime.Class("Lens.Gameplay.Modules.Azur.EWorldObjectType");
                    for (const auto* name : {"FixedEnemies", "RandomEnemies"}) {
                        auto* field = runtime.TryField(typeClass, name,
                            "Lens.Gameplay.Modules.Azur.EWorldObjectType", true);
                        if (field == nullptr) continue;
                        auto type = runtime.Static<std::int32_t>(field);
                        if (const auto* req = runtime.TryMethod(
                                runtime.Api().v1.il2cpp_object_get_class(map),
                                "RequestDynamicMapObjectIds", "System.Void",
                                {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType",
                                 "System.Action<System.Collections.Generic.List<System.Int32>>"})) {
                            runtime.Invoke(req, map, {&mapId, &type, nullptr});
                            detail += " ids";
                        }
                    }
                }
                const auto after = MonsterCount(runtime);
                int specialsAfter = 0;
                {
                    std::scoped_lock guard(c.markerLock);
                    specialsAfter = static_cast<int>(c.mapSpecials.size());
                }
                const std::string beforeText = std::to_string(before);
                const std::string afterText = std::to_string(after);
                const std::string specialsBeforeText = std::to_string(specialsBefore);
                const std::string specialsAfterText = std::to_string(specialsAfter);
                const std::string_view args[]{detail, beforeText, afterText,
                    specialsBeforeText, specialsAfterText};
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    c.text.Format("log.sync_probe",
                        "Map sync probe {0}: monsters {1}->{2}, specials {3}->{4}", args));
                if (before >= 0 && after > before + 40) {
                    c.syncLocked = true;
                    ReportError(c, "map sync probe: monster growth too high, experiment locked");
                }
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "map sync probe failed"); }
        }
        if (settings.injectProbe == 0) c.injectRan = false;
        if (settings.injectProbe != 0 && !c.injectRan) {
            std::int32_t binderId = 0;
            float binderX = 0, binderY = 0, binderZ = 0;
            {
                std::scoped_lock guard(c.markerLock);
                if (!c.markers.empty()) {
                    binderId = c.markers.front().id;
                    binderX = static_cast<float>(c.markers.front().position[0]);
                    binderY = static_cast<float>(c.markers.front().position[1]);
                    binderZ = static_cast<float>(c.markers.front().position[2]);
                }
            }
            if (binderId <= 0) {
                if (!c.injectWaitLogged) {
                    c.injectWaitLogged = true;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Text("log.inject_bind", "HUD insert: waiting for a monster to bind"));
                }
            }
            float playerCheck[3]{};
            const bool playerReady = PlayerPosition(runtime, playerCheck) &&
                (std::fabs(playerCheck[0]) + std::fabs(playerCheck[1]) +
                 std::fabs(playerCheck[2]) > 1.f);
            if (!playerReady) {
                if (!c.injectPosLogged) {
                    c.injectPosLogged = true;
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Text("log.inject_pos",
                            "HUD insert: waiting for a valid player position"));
                }
                return Ok();
            }
            c.injectRan = true;
            try {
                auto* store = MapStoreObject(runtime);
                auto* list = store ? runtime.Ref(store, "m_specialPets", "@ref") : nullptr;
                if (list == nullptr && store != nullptr)
                    list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
                if (store == nullptr || list == nullptr) {
                    ReportError(c, "inject: MapStore or list is null");
                } else {
                    auto* listClass = runtime.Api().v1.il2cpp_object_get_class(list);
                    const auto count = [&]() {
                        return runtime.Value<std::int32_t>(runtime.Invoke(
                            runtime.Method(listClass, "get_Count", "System.Int32"), list));
                    };
                    const auto before = count();
                    float player[3]{};
                    const bool hasPosition = PlayerPosition(runtime, player);
                    Vec3f position{};
                    if (hasPosition) position = Vec3f{player[0] + 5.f, player[1], player[2]};
                    const auto mapIdU = static_cast<std::uint32_t>(
                        WorldId(runtime, AzurWorldInstance(runtime)));
                    const auto* upsert = runtime.TryMethod(
                        runtime.Api().v1.il2cpp_object_get_class(store),
                        "UpsertSpecialMonsterFromMail", "System.Void",
                        {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32",
                         "UnityEngine.Vector3"});
                    if (upsert != nullptr && hasPosition) {
                        const auto attempt = [&](const char* tag, std::uint32_t a,
                                                 std::uint32_t b, std::uint32_t c2,
                                                 std::uint32_t d) {
                            runtime.Invoke(upsert, store, {&a, &b, &c2, &d, &position});
                            const std::string countText = std::to_string(count());
                            const std::string_view args[]{std::string_view(tag), countText};
                            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                c.text.Format("log.upsert_try", "Upsert {0}: entries={1}",
                                    args));
                        };
                        attempt("A", 500220, 1, mapIdU, 0);
                        attempt("B", 0, 500220, 1, mapIdU);
                        attempt("C", mapIdU, 500220, 1, 0);
                        std::int32_t markerId = binderId;
                        if (markerId > 0) {
                            position = Vec3f{binderX, binderY, binderZ};
                            attempt("D", mapIdU, 500220, 1,
                                static_cast<std::uint32_t>(markerId));
                            attempt("E", mapIdU, static_cast<std::uint32_t>(markerId), 500220, 1);
                        } else {
                            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                c.text.Text("log.inject_bind",
                                    "HUD inject: no loaded monster to bind"));
                        }
                    }
                    auto after = count();
                    const auto* setPos = runtime.TryMethod(
                        runtime.Api().v1.il2cpp_object_get_class(store),
                        "SetSpecialMonsterPos", "System.Void",
                        {"Protocal.Cs.WorldSpecialMonster", "UnityEngine.Vector3"});
                    if (after > before && hasPosition && setPos != nullptr) {
                        if (const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref",
                                {"System.Int32"})) {
                            std::int32_t last = after - 1;
                            auto* added = runtime.Invoke(item, list, {&last});
                            if (added != nullptr)
                                runtime.Invoke(setPos, store, {added, &position});
                        }
                    }
                    if (after == before) {
                        auto* entry = runtime.New("Protocal.Cs.WorldSpecialMonster");
                        auto* entryClass = runtime.Api().v1.il2cpp_object_get_class(entry);
                        const auto setInt = [&](const char* name, std::int32_t value) {
                            if (const auto* method = runtime.TryMethod(entryClass, name,
                                    "System.Void", {"System.Int32"}))
                                runtime.Invoke(method, entry, {&value});
                        };
                        const auto mapId = WorldId(runtime, AzurWorldInstance(runtime));
                        setInt("set_mapId", mapId);
                        setInt("set_petId", 500220);
                        setInt("set_specialType", 1);
                        setInt("set_objId", binderId);
                        setInt("set_groupId", 0);
                        setInt("set_index", 0);
                        bool yes = true, no = false;
                        if (const auto* method = runtime.TryMethod(entryClass, "set_init",
                                "System.Void", {"System.Boolean"}))
                            runtime.Invoke(method, entry, {&yes});
                        if (const auto* method = runtime.TryMethod(entryClass,
                                "set_isRandomMonster", "System.Void", {"System.Boolean"}))
                            runtime.Invoke(method, entry, {&no});
                        if (hasPosition) {
                            if (const auto* toServer = runtime.TryMethod("ProtoHelper",
                                    "ToServerPos", "Protocal.Cs.Position",
                                    {"UnityEngine.Vector3"}, true)) {
                                try {
                                    if (auto* serverPos = runtime.Invoke(toServer, nullptr,
                                            {&position})) {
                                        if (const auto* setPosField = runtime.TryMethod(
                                                entryClass, "set_pos", "System.Void",
                                                {"Protocal.Cs.Position"}))
                                            runtime.Invoke(setPosField, entry, {serverPos});
                                    }
                                } catch (...) {}
                            }
                        }
                        if (const auto* add = runtime.TryMethod(listClass, "Add", "System.Void",
                                {"Protocal.Cs.WorldSpecialMonster"}))
                            runtime.Invoke(add, list, {entry});
                        if (hasPosition) {
                            if (const auto* setPos = runtime.TryMethod(
                                    runtime.Api().v1.il2cpp_object_get_class(store),
                                    "SetSpecialMonsterPos", "System.Void",
                                    {"Protocal.Cs.WorldSpecialMonster", "UnityEngine.Vector3"}))
                                runtime.Invoke(setPos, store, {entry, &position});
                        }
                        after = count();
                    }
                    if (after > before) {
                        if (const auto* item = runtime.TryMethod(listClass, "get_Item", "@ref",
                                {"System.Int32"})) {
                            std::int32_t last = after - 1;
                            auto* added = runtime.Invoke(item, list, {&last});
                            if (added != nullptr) {
                                try {
                                    std::int32_t event = runtime.Enum(
                                        "Azur.Gameplay.GameEvent.EWorldEvent",
                                        "OnSpecialMonsterDataAdd");
                                    auto* payload = runtime.New("Azur.Gameplay.Core.VarList");
                                    if (const auto* addObject = runtime.TryMethod(
                                            runtime.Api().v1.il2cpp_object_get_class(payload),
                                            "AddObject", "System.Void", {"System.Object"}))
                                        runtime.Invoke(addObject, payload, {added});
                                    if (auto* hud = HudManager(runtime)) {
                                        if (const auto* handler = runtime.TryMethod(
                                                runtime.Api().v1.il2cpp_object_get_class(hud),
                                                "OnSpecialMonsterDataAdd", "System.Void",
                                                {"Azur.Gameplay.GameEvent.EWorldEvent",
                                                 "Azur.Gameplay.Core.VarList"}))
                                            runtime.Invoke(handler, hud, {&event, payload});
                                    }
                                    const std::string eventText = std::to_string(event);
                                    const std::string_view args[]{eventText};
                                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                        c.text.Format("log.hud_event",
                                            "HUD event OnSpecialMonsterDataAdd sent ({0})",
                                            args));
                                } catch (const std::exception& e) {
                                    ReportError(c, e.what());
                                } catch (...) {
                                    ReportError(c, "hud event failed");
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
                    }
                    const std::string beforeText = std::to_string(before);
                    const std::string afterText = std::to_string(after);
                    const std::string_view args[]{beforeText, afterText, visible ? "1" : "0"};
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        c.text.Format("log.inject_probe",
                            "HUD inject: entries {0}->{1} trigger={2}", args));
                }
            } catch (const std::exception& e) { ReportError(c, e.what()); }
            catch (...) { ReportError(c, "inject probe failed"); }
        }
        if (settings.hudProbe != 0 && now >= c.nextHudProbe) {            c.nextHudProbe = now + std::chrono::seconds(15);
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
                        int count = 0;
                        int moved = 0;
                        auto* list = runtime.Ref(store, "m_specialPets", "@ref");
                        if (list == nullptr)
                            list = runtime.Ref(store, "m_specialPets_sunc", "@ref");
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
                                const int limit = count < 64 ? count : 64;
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
        c.nextScan = now + std::chrono::milliseconds(
            static_cast<int>(std::lround(std::clamp(settings.interval, 0.2f, 5.f) * 1000.f)));
        native_aura::Options options;
        options.radius = 200.f;
        options.targets = 4096; // no per-pass target cap
        options.maxHits = 256;  // per-target safety cap; the loop runs until dead
        options.hitBudget = 600; // per-pass safety cap on game-thread invocations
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
        auto killed = c.aura.Pass(*api, options);
        std::uint64_t killedCount = killed.kills;
        std::uint64_t passHits = killed.hits;
        std::uint64_t passSeen = killed.sightings.size();
        c.kills.fetch_add(killed.kills, std::memory_order_relaxed);
        if (!killed.error.empty()) ReportError(c, killed.error);
        std::uint64_t weakenedCount{};
        std::vector<Marker> markers;
        if (settings.keepRare != 0) {
            options.maxHits = 256;
            options.hitBudget = 200;
            options.includeShiny = true;
            options.includeColorful = true;
            options.keepHp = true;
            options.rareOnly = true;
            options.keepPercent = keepHpPercent;
            options.speciesKeepPercent = keepHpPercent;
            auto rare = c.aura.Pass(*api, options);
            weakenedCount = rare.weakened;
            passHits += rare.hits;
            passSeen += rare.sightings.size();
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
        if (now >= c.nextStatsLog) {
            c.nextStatsLog = now + std::chrono::seconds(5);
            const std::string killedText = std::to_string(killedCount);
            const std::string weakenedText = std::to_string(weakenedCount);
            const std::string monstersText = std::to_string(MonsterCount(runtime));
            const std::string hitsText = std::to_string(passHits);
            const std::string seenText = std::to_string(passSeen);
            const std::string_view args[]{killedText, weakenedText, monstersText, hitsText,
                seenText};
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                c.text.Format("log.pass_stats",
                    "Pass stats: killed {0}, weakened {1}, monsters {2}, hits {3}, seen {4}",
                    args));
            if (killedCount == 0 && passHits > 0) {
                const std::string idText = std::to_string(killed.debugId);
                const std::string hpText = std::to_string(static_cast<long long>(killed.debugHp));
                const std::string baseText =
                    std::to_string(static_cast<long long>(killed.debugBase));
                const std::string afterText =
                    std::to_string(static_cast<long long>(killed.debugHpAfter));
                const std::string_view debugArgs[]{idText, hpText, baseText, afterText};
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    c.text.Format("log.pass_debug",
                        "First target: id={0} hp={1} dmg={2} after={3}", debugArgs));
            }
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
            try {
                Runtime runtime(*api, &c.cache);
                RestoreHudRange(runtime, c);
            } catch (...) {}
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
    if (ui->draw_entity_label == nullptr || ui->draw_entity_box3d == nullptr ||
        c.entities == nullptr || c.entities->camera == nullptr) {
        if (Clock::now() >= c.nextDrawLog) {
            c.nextDrawLog = Clock::now() + std::chrono::seconds(5);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                c.text.Text("log.draw_unavailable",
                    "Draw specials: entity draw APIs unavailable"));
        }
        return;
    }
    std::vector<MapSpecial> specials;
    { std::scoped_lock guard(c.markerLock); specials = c.mapSpecials; }
    if (specials.empty()) return;
    CabbirdEspCameraV1 camera{sizeof(camera)};
    if (!Succeeded(c.entities->camera(c.entities->user, &camera))) {
        if (Clock::now() >= c.nextDrawLog) {
            c.nextDrawLog = Clock::now() + std::chrono::seconds(5);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                c.text.Text("log.draw_camera", "Draw specials: camera unavailable"));
        }
        return;
    }
    if (Clock::now() >= c.nextDrawLog) {
        c.nextDrawLog = Clock::now() + std::chrono::seconds(5);
        const std::string countText = std::to_string(specials.size());
        const std::string xText = std::to_string(static_cast<int>(specials.front().position[0]));
        const std::string yText = std::to_string(static_cast<int>(specials.front().position[1]));
        const std::string zText = std::to_string(static_cast<int>(specials.front().position[2]));
        const std::string_view args[]{countText, xText, yText, zText};
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            c.text.Format("log.draw_specials",
                "Draw specials: {0} entries, first=({1},{2},{3})", args));
    }
    int shown{};
    for (const auto& special : specials) {
        if (shown++ >= 12) break;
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
        static_cast<void>(ui->draw_entity_box3d(ui->user, &camera, &bounds, &style));
        const std::string text = special.label + "  " + DistanceText(special.distance);
        static_cast<void>(ui->draw_entity_label(ui->user, &camera, &bounds,
            StringView(text), style.color_rgba));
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
        checkbox("settings.hud_range_on", "Beyond view: native HUD range", settings.hudRangeOn);
        c.ui->slider_float(c.ui->user,
            StringView(c.text.Text("settings.hud_range", "HUD range (m)")),
            &settings.hudRange, 100.f, 5000.f);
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
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.running.store(false, std::memory_order_release);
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
        StringView("AzurPromiliaFree"), StringView("1.19.5"), Load, Start, Stop, Unload, Update, Draw};
    return {CABBIRD_STATUS_V1_OK, 0, {}};
}
