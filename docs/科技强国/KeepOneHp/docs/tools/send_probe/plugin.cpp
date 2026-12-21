// Network probe: hooks Azur.Gameplay.Core.Net.MainChannel.Send and records the
// message id of every outbound packet. Read-only; the original is always called.
// Offsets (msgId=2, protoData=8) come from GlobalExtermination's working hook.
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"
#include "cabbird/plugin_support/native_runtime.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace {
using namespace cabbird::sdk;
CabbirdStatusV1 Status(std::uint32_t c);
CabbirdStatusV1 Success();

constexpr std::string_view kModule = "GameAssembly.dll";
constexpr const char* kChannel = "Azur.Gameplay.Core.Net.MainChannel";
constexpr const char* kMsg = "Azur.Gameplay.Core.Net.INetMsg";

constexpr std::uint32_t kRing = 1024;
struct Rec { std::uint32_t tick; std::uint16_t msgId; std::uint16_t pad; std::uintptr_t proto; };
Rec g_ring[kRing];
std::atomic<std::uint32_t> g_write{};
std::atomic<std::uint32_t> g_read{};
std::atomic<std::uint32_t> g_calls{};

const CabbirdCoreServiceV1* g_core{};
const CabbirdHookServiceV1* g_hook{};
std::uintptr_t g_orig{};
CabbirdGenerationHandleV1 g_handle{};
std::atomic_bool g_running{};
std::atomic_bool g_installed{};
const CabbirdUnityMetadataServiceV1* g_meta{};
const CabbirdIl2CppServiceV2* g_il2cpp{};

CabbirdStatusV1 Status(std::uint32_t c) { return {c, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
void Log(const std::string& t) {
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(t));
}

// MainChannel.Send(INetMsg): ABI is (self=rcx, message=rdx, method=r8).
void __fastcall SendDetour(void* self, void* message, void* method) noexcept {
    try {
        g_calls.fetch_add(1, std::memory_order_relaxed);
        if (message) {
            const auto base = reinterpret_cast<std::uintptr_t>(message);
            std::uint16_t msgId{};
            std::uintptr_t proto{};
            std::memcpy(&msgId, reinterpret_cast<const void*>(base + 2), sizeof(msgId));
            std::memcpy(&proto, reinterpret_cast<const void*>(base + 8), sizeof(proto));
            const auto i = g_write.load(std::memory_order_relaxed);
            if (i - g_read.load(std::memory_order_acquire) < kRing) {
                g_ring[i % kRing] = {i, msgId, 0, proto};
                g_write.store(i + 1, std::memory_order_release);
            }
        }
    } catch (...) {}
    if (g_orig) {
        using Fn = void(__fastcall*)(void*, void*, void*);
        reinterpret_cast<Fn>(g_orig)(self, message, method);
    }
}

std::uintptr_t g_deadOrig{}, g_remoteOrig{};
CabbirdGenerationHandleV1 g_deadH{}, g_remoteH{};
std::atomic<std::uint32_t> g_deadCalls{}, g_remoteCalls{};
std::atomic_bool g_block_dead{false};
void __fastcall DeadDetour(void* self, void* method) noexcept {
    g_deadCalls.fetch_add(1, std::memory_order_relaxed);
    // The boss death arrives through this LOCAL path (measured: local=1 remote=0),
    // so skipping the original here is what actually keeps it alive.
    if (g_block_dead.load(std::memory_order_relaxed)) return;
    if (g_deadOrig) reinterpret_cast<void(__fastcall*)(void*, void*)>(g_deadOrig)(self, method);
}
void __fastcall RemoteDeadDetour(void* self, void* method) noexcept {
    g_remoteCalls.fetch_add(1, std::memory_order_relaxed);
    if (g_remoteOrig) reinterpret_cast<void(__fastcall*)(void*, void*)>(g_remoteOrig)(self, method);
}
bool HookVoid(const char* type, const char* name, void* detour,
    std::uintptr_t& orig, CabbirdGenerationHandleV1& handle) {
    const CabbirdUnityMethodRequestV1 req{sizeof(req), CABBIRD_UNITY_METHOD_V1_INSTANCE,
        StringView(kModule), StringView(type), StringView(name),
        StringView("System.Void"), nullptr, 0};
    CabbirdUnityMethodResultV1 res{sizeof(res)};
    const auto st = g_meta->resolve_method(g_meta->user, &req, &res);
    if (!Succeeded(st) || !res.address) {
        Log(std::string("death hook resolve failed: ") + name + " code=" + std::to_string(st.code));
        return false;
    }
    CabbirdHookRequestV1 hr{sizeof(hr), CABBIRD_HOOK_V1_FUNCTION, res.address, detour,
        StringView(name)};
    const auto created = g_hook->create(g_hook->user, &hr, &orig, &handle);
    Log(std::string("death hook ") + name + " create=" + std::to_string(created.code));
    return Succeeded(created);
}
std::atomic<std::uint32_t> g_inject_calls{}, g_buff_exec{}, g_inject_exec{}, g_lock_exec{};
std::atomic<std::int32_t> g_last_cfg{-1}, g_last_t1{-1}, g_last_t2{-1}, g_last_a2{-1};
std::uintptr_t g_orig_inject{}, g_orig_buffexec{}, g_orig_injectexec{}, g_orig_lockexec{};
CabbirdGenerationHandleV1 g_h_inject{}, g_h_buffexec{}, g_h_injectexec{}, g_h_lockexec{};
void __fastcall InjectDetour(std::int32_t a, std::int32_t b, std::int32_t c, std::int32_t d,
    void* rest) noexcept {
    g_inject_calls.fetch_add(1, std::memory_order_relaxed);
    g_last_cfg.store(a, std::memory_order_relaxed);
    g_last_a2.store(b, std::memory_order_relaxed);
    g_last_t1.store(c, std::memory_order_relaxed);
    g_last_t2.store(d, std::memory_order_relaxed);
    if (g_orig_inject) {
        using Fn = void(__fastcall*)(std::int32_t, std::int32_t, std::int32_t, std::int32_t, void*);
        reinterpret_cast<Fn>(g_orig_inject)(a, b, c, d, rest);
    }
}
void __fastcall BuffExecDetour(void* self, void* method) noexcept {
    g_buff_exec.fetch_add(1, std::memory_order_relaxed);
    if (g_orig_buffexec) reinterpret_cast<void(__fastcall*)(void*, void*)>(g_orig_buffexec)(self, method);
}
void __fastcall InjectExecDetour(void* self, void* method) noexcept {
    g_inject_exec.fetch_add(1, std::memory_order_relaxed);
    if (g_orig_injectexec) reinterpret_cast<void(__fastcall*)(void*, void*)>(g_orig_injectexec)(self, method);
}
void __fastcall LockExecDetour(void* self, void* method) noexcept {
    g_lock_exec.fetch_add(1, std::memory_order_relaxed);
    if (g_orig_lockexec) reinterpret_cast<void(__fastcall*)(void*, void*)>(g_orig_lockexec)(self, method);
}
CabbirdStatusV1 CABBIRD_CALL Install(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        cabbird::plugins::native::Cache cache;
        cabbird::plugins::native::Runtime r(*api, &cache);
        const char* classes[] = {
            "Lens.Gameplay.Modules.BigWorld.Service.DamageNetwork",
            "Lens.Gameplay.Modules.BigWorld.Service.BasicInfoNetwork",
            "Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork",
            "Lens.Gameplay.Modules.BigWorld.Service.BattlePropertyNetWork",
            "Lens.Framework.Utility.ICombatNumericalUnit"};
        for (const char* className : classes) {
        auto* cls = r.Class(className);
        if (cls) {
            std::string out;
            void* iter = nullptr;
            while (auto* m = r.Api().v1.il2cpp_class_get_methods(cls, &iter)) {
                try {
                    out += std::string(r.Api().v1.il2cpp_method_get_name(m)) + "/" +
                        std::to_string(r.Api().v1.il2cpp_method_get_param_count(m)) + " ";
                } catch (...) {}
            }
            Log(std::string(className) + " methods: " + out);
            // Resolve the AliveStateNetwork field by name+type via the metadata
            // service; no hardcoded offset and no ABI guessing.
            CabbirdUnityFieldRequestV1 freq{sizeof(freq), sizeof(void*),
                StringView("Lens.Gameplay.Modules.BigWorld.AliveEntity"),
                StringView("<aliveStateNetwork>k__BackingField"),
                StringView("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork")};
            CabbirdUnityFieldResultV1 fres{sizeof(fres)};
            const auto fst = g_meta->resolve_instance_field(g_meta->user, &freq, &fres);
            Log("AliveEntity.aliveStateNetwork code=" + std::to_string(fst.code) +
                " offset=" + std::to_string(fres.offset) +
                " size=" + std::to_string(fres.storage_size));
        }
        }
    } catch (...) {}
    try {
        if (!g_meta || !g_hook) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const CabbirdStringViewV1 args[]{StringView(kMsg)};
        CabbirdUnityMethodRequestV1 req{sizeof(req), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            StringView(kModule), StringView(kChannel), StringView("Send"),
            StringView("System.Void"), args, 1};
        CabbirdUnityMethodResultV1 res{sizeof(res)};
        const auto st = g_meta->resolve_method(g_meta->user, &req, &res);
        if (!Succeeded(st) || !res.address) {
            Log("send hook: resolve failed code=" + std::to_string(st.code));
            return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        }

        CabbirdHookRequestV1 hr{sizeof(hr), CABBIRD_HOOK_V1_FUNCTION, res.address,
            reinterpret_cast<void*>(&SendDetour), StringView("send-probe")};
        const auto created = g_hook->create(g_hook->user, &hr, &g_orig, &g_handle);
        // Death paths: RemoteEntityDead is the server-driven one; Dead is the local one.
        HookVoid("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork", "RemoteEntityDead",
            reinterpret_cast<void*>(&RemoteDeadDetour), g_remoteOrig, g_remoteH);
        // Element chain: everything the dumpling touches.
        {
            const CabbirdStringViewV1 injArgs[] = {
                StringView("System.Int32"), StringView("System.Int32"), StringView("System.Int32"),
                StringView("System.Int32"),
                StringView("Lens.Gameplay.Modules.BigWorld.AddElementStruct"),
                StringView("CustomBattleVerifyInfo"),
                StringView("System.Collections.Generic.List<Protocal.Cs.AttributeEntry>"),
                StringView("System.Int32"),
                StringView("System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>"),
                StringView("System.Int32"), StringView("System.UInt64"), StringView("System.Int32")};
            const CabbirdUnityMethodRequestV1 ireq{sizeof(ireq), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.AliveElementSystem"),
                StringView("InjectElement"), StringView("System.Void"), injArgs, 12};
            CabbirdUnityMethodResultV1 ires{sizeof(ires)};
            const auto ist = g_meta->resolve_method(g_meta->user, &ireq, &ires);
            Log("inject resolve code=" + std::to_string(ist.code));
            if (Succeeded(ist) && ires.address) {
                CabbirdHookRequestV1 ihr{sizeof(ihr), CABBIRD_HOOK_V1_FUNCTION, ires.address,
                    reinterpret_cast<void*>(&InjectDetour), StringView("inject")};
                static_cast<void>(g_hook->create(g_hook->user, &ihr, &g_orig_inject, &g_h_inject));
            }
        }
        HookVoid("Lens.Gameplay.Modules.BigWorld.BuffElement", "Execute",
            reinterpret_cast<void*>(&BuffExecDetour), g_orig_buffexec, g_h_buffexec);
        HookVoid("Lens.Gameplay.Modules.BigWorld.BuffElement", "ExecuteInjectElements",
            reinterpret_cast<void*>(&InjectExecDetour), g_orig_injectexec, g_h_injectexec);
        HookVoid("Lens.Gameplay.Modules.BigWorld.LockHpElement", "Execute",
            reinterpret_cast<void*>(&LockExecDetour), g_orig_lockexec, g_h_lockexec);
        HookVoid("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork", "Dead",
            reinterpret_cast<void*>(&DeadDetour), g_deadOrig, g_deadH);
        Log("send hook: rva=0x" + std::to_string(res.rva) + " create=" +
            std::to_string(created.code) + " orig=" + std::to_string(g_orig));
        g_installed.store(true);
        return created;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** ctx) {
    if (!host || !ctx) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *ctx = nullptr;
    try {
        const Host sv(host);
        g_core = sv.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_hook = sv.Query<CabbirdHookServiceV1>(CABBIRD_HOOK_SERVICE_V1_ID).get();
        auto meta = sv.Query<CabbirdUnityMetadataServiceV1>(CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        g_meta = meta.get();
        const auto il = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        g_il2cpp = il && il->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il.get() : nullptr;
        if (!g_core || !g_hook || !g_meta || !g_il2cpp || !g_il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void*) { g_running.store(true); return Success(); }
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) {
    g_running.store(false);
    if (g_hook && g_handle.id) static_cast<void>(g_hook->release(g_hook->user, g_handle));
    g_handle = {};
    g_orig = 0;
    return Success();
}
void CABBIRD_CALL Unload(void*) { g_core = nullptr; g_hook = nullptr; g_meta = nullptr; g_il2cpp = nullptr; }
void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1*) {}


void CABBIRD_CALL Update(void*, double) {
    if (!g_running.load()) return;
    if (!g_installed.load()) {
        // resolve_method and hook creation are Game-domain only (code 7 otherwise).
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, Install, nullptr));
    }
    auto r = g_read.load(std::memory_order_acquire);
    const auto w = g_write.load(std::memory_order_acquire);
    if (r == w) return;
    std::string out = "send calls=" + std::to_string(g_calls.load()) + "\n";
    std::uint32_t shown{};
    for (; r != w && shown < 40; ++r, ++shown) {
        const auto& rec = g_ring[r % kRing];
        out += "  msgId=" + std::to_string(rec.msgId) + " proto=" + std::to_string(rec.proto) + "\n";
    }
    g_read.store(r, std::memory_order_release);
    Log("[SEND-PROBE]\n" + out + "  elem: inject=" +
        std::to_string(g_deadCalls.load()) + " remote=" + std::to_string(g_remoteCalls.load()) +
        " | inject=" + std::to_string(g_inject_calls.load()) +
        " cfg=" + std::to_string(g_last_cfg.load()) +
        " t1=" + std::to_string(g_last_t1.load()) +
        " t2=" + std::to_string(g_last_t2.load()) +
        " a2=" + std::to_string(g_last_a2.load()) +
        " buffExec=" + std::to_string(g_buff_exec.load()) +
        " injExec=" + std::to_string(g_inject_exec.load()) +
        " lockExec=" + std::to_string(g_lock_exec.load()) + "\n");
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.send-probe"), StringView("Send Probe"), StringView("yandifei"),
        StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
