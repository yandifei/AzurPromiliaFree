#pragma once
// Kibo ring against an NPC: ClientKiboDuelType.KiboRing_PVE only, never a mode with a real opponent.
// The server settles the ring by knock-outs, so there is no finish request to send: knocking out
// every enemy fighter wins the match, and the game's own HP lock keeps our fighters standing.
#include "cabbird/plugin_support/native_aura.hpp"

#include <exception>
#include <map>
#include <utility>

namespace combat {
namespace native = cabbird::plugins::native;
namespace native_aura = cabbird::plugins::native_aura;

class Ring final {
    using Object = CabbirdIl2CppObjectV1;
    static constexpr const char* kApi = "Lens.Gameplay.Modules.BigWorld.KiboDuelAPI";
    static constexpr const char* kArena = "Azur.Gameplay.KiboDuelArena.KiboDuelArenaManager";
    static constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    static constexpr const char* kStatus = "Protocal.Cs.KiboDuelArenaStatus";
public:
    bool Owned() const noexcept { return !guards_.empty(); }
    void Pass(const CabbirdIl2CppApiV2& api, bool kill, bool guard, std::uint32_t maxHits, native_aura::Aura& aura) {
        native::Runtime r(api, &cache_);
        const bool inRing = InRing(r);
        if (!guard || !inRing) Release(r);
        if (!inRing) return;
        if (guard) Guard(r);
        if (!kill) return;
        auto* manager = r.Static<Object*>(r.Field(kApi, "m_CurKiboDuelMgr", "Lens.Gameplay.Modules.BigWorld.IKiboDuelMgr", true));
        if (!manager || !r.Is(manager, r.Class(kArena))) return;
        // Hits only land on the server while the fight phase runs; earlier ones are wasted.
        const auto status = r.Value<std::int32_t>(r.Invoke(r.Method(kArena, "get_serverStatus", kStatus), manager));
        if (status != r.Enum(kStatus, "KiboDuelArenaStatusRegular")) return;
        const auto enemies = r.Ints(r.Invoke(r.Method(kArena, "GetEnemyListEnitityId",
            "System.Collections.Generic.List<System.Int32>"), manager));
        const auto result = aura.Strike(api, enemies, maxHits);
        native::Require(result.error.empty(), result.error);
    }
    void Release(const CabbirdIl2CppApiV2& api) {
        if (guards_.empty()) return;
        native::Runtime r(api, &cache_);
        Release(r);
    }
private:
    using Key = std::pair<std::int32_t, std::uint64_t>;
    bool InRing(native::Runtime& r) {
        if (!r.Value<bool>(r.Invoke(r.Method(kApi, "IsInKiBoArena", "System.Boolean", {}, true)))) return false;
        const auto type = r.Static<std::int32_t>(r.Field(kApi, "kiboDuelType", "Lens.Gameplay.Modules.BigWorld.ClientKiboDuelType", true));
        return type == r.Enum("Lens.Gameplay.Modules.BigWorld.ClientKiboDuelType", "KiboRing_PVE");
    }
    static Object* Data(native::Runtime& r, std::int32_t id) {
        auto* handle = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.EntityManager", "GetEntity", kHandle, {"System.Int32"}, true), nullptr, {&id});
        if (!handle || !r.Value<bool>(r.Invoke(r.Method(kHandle, "IsValid", "System.Boolean"), handle))) return nullptr;
        auto* entity = r.Invoke(r.Method(kHandle, "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity"), handle);
        return entity ? r.Ref(entity, "data") : nullptr;
    }
    static Object* HpProperty(native::Runtime& r, Object* data) {
        auto* property = r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(data), "get_aliveProperty",
            "Lens.Gameplay.Modules.BigWorld.AliveProperty"), data);
        native::Require(property != nullptr, "Ring alive property is unavailable");
        return property;
    }
    static std::uint64_t Uuid(native::Runtime& r, Object* data) { return r.Read<std::uint64_t>(data, "UUID", "System.UInt64"); }
    void Guard(native::Runtime& r) {
        const auto own = r.Ints(r.Invoke(r.Method(kApi, "GetKiboArenaSelfInFightEntityIds",
            "System.Collections.Generic.List<System.Int32>", {}, true)));
        for (const auto id : own) {
            auto* data = Data(r, id);
            if (!data) continue;
            const Key key{id, Uuid(r, data)};
            if (guards_.contains(key)) continue;
            auto* property = HpProperty(r, data);
            std::int32_t lower = 10000, upper = 10000;
            bool total{};
            guards_[key] = r.Value<std::int32_t>(r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.AliveProperty", "AddLockHpData",
                "System.Int32", {"System.Int32", "System.Int32", "System.Boolean"}), property, {&lower, &upper, &total}));
        }
    }
    // Every guard is removed even when one pet fails; the first failure is reported.
    void Release(native::Runtime& r) {
        std::exception_ptr first;
        for (auto it = guards_.begin(); it != guards_.end(); it = guards_.erase(it)) {
            try {
                auto* data = Data(r, it->first.first);
                if (!data || Uuid(r, data) != it->first.second) continue;
                auto lock = it->second;
                r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.AliveProperty", "RemoveLockHpData", "System.Void",
                    {"System.Int32"}), HpProperty(r, data), {&lock});
            } catch (...) { if (!first) first = std::current_exception(); }
        }
        if (first) std::rethrow_exception(first);
    }
    native::Cache cache_;
    std::map<Key, std::int32_t> guards_;
};
} // namespace combat
