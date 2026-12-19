// Dumps the exact types this investigation needs through the host's
// cabbird.unity.dump service. Previous attempt produced no file and no log, so
// every step of `run` is now reported: status code, state, counts and faults.
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/unity.h"

#include <atomic>
#include <string>
#include <vector>

namespace {
using namespace cabbird::sdk;

const CabbirdCoreServiceV1* g_core{};
const CabbirdUnityDumpServiceV1* g_dump{};
std::atomic_bool g_running{};
std::atomic_bool g_done{};
std::string g_status;
std::wstring g_path;
std::size_t g_index{};
bool g_inflight{};

CabbirdStatusV1 Status(std::uint32_t c) { return {c, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
void Log(const std::string& t) {
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(t));
}

// One class filter per pass: the service accepts a single substring.
const char* kFilters[] = {
    "ConfigTBuffElementParams",
    "ConfigTBuffElementParams.EKiBoApplyType",
    "BuffElement",
    "LockHpElement",
    "AliveElementSystem",
    "MultipleHpInfoHandler",
    "TDBuffInfoTable",
    "TDBuffInfo",
    "AliveProperty",
    "AliveData",
};

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** ctx) {
    if (!host || !ctx) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *ctx = nullptr;
    try {
        const Host sv(host);
        g_core = sv.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_dump = sv.Query<CabbirdUnityDumpServiceV1>(CABBIRD_UNITY_DUMP_SERVICE_V1_ID).get();
        if (!g_dump || g_dump->struct_size < sizeof(*g_dump) || !g_dump->run)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void*) { g_running.store(true); return Success(); }
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) { g_running.store(false); return Success(); }
void CABBIRD_CALL Unload(void*) { g_core = nullptr; g_dump = nullptr; }

void CABBIRD_CALL Update(void*, double) {
    if (!g_running.load()) return;
    try {
        constexpr std::size_t count = sizeof(kFilters) / sizeof(kFilters[0]);
        // The service is asynchronous: `run` reports PENDING and rejects a second
        // request (code 8) until `state` leaves PENDING, so the walk is stepped.
        if (!g_inflight) {
            if (g_index >= count) { g_done.store(true); return; }
            const char* filter = kFilters[g_index];
            // ASCII path: the previous non-ASCII output directory produced
            // state=FAILED with class_count>0 and bytes=0 (write stage failure).
            g_path = L"A:\\AzurPromilia\\dsh-dump-" +
                std::wstring(filter, filter + std::strlen(filter)) + L".txt";
            CabbirdDumpRequestV1 req{};
            req.struct_size = sizeof(req);
            req.flags = CABBIRD_DUMP_V1_FIELDS | CABBIRD_DUMP_V1_METHODS;
            req.image_filter = "Azur";
            req.image_filter_size = 4;
            req.output_path = g_path.c_str();
            req.output_path_length = static_cast<std::uint32_t>(g_path.size());
            req.class_filter = filter;
            req.class_filter_size = static_cast<std::uint32_t>(std::strlen(filter));
            CabbirdDumpResultV1 res{};
            res.struct_size = sizeof(res);
            const auto st = g_dump->run(g_dump->user, &req, &res);
            g_inflight = true;
            g_status = std::string(filter) + ": run code=" + std::to_string(st.code) +
                " state=" + std::to_string(res.state);
            Log("[DUMPPER] " + g_status);
            return;
        }
        CabbirdDumpResultV1 res{};
        res.struct_size = sizeof(res);
        const auto st = g_dump->state(g_dump->user, &res);
        if (st.code != 0 || res.state == CABBIRD_DUMP_V1_RESULT_PENDING) return;
        const char* filter = kFilters[g_index];
        g_status = std::string(filter) + ": final state=" + std::to_string(res.state) +
            " cls=" + std::to_string(res.class_count) +
            " m=" + std::to_string(res.method_count) +
            " bytes=" + std::to_string(res.bytes_written) +
            " faults=" + std::to_string(res.contained_faults) +
            " in=" + std::to_string(res.method_rva_inside) +
            " out=" + std::to_string(res.method_rva_outside);
        Log("[DUMPPER] " + g_status);
        g_inflight = false;
        ++g_index;
    } catch (const std::exception& e) {
        g_status = std::string("failed: ") + e.what();
        Log("[DUMPPER] " + g_status);
        g_inflight = false;
        ++g_index;
    } catch (...) { g_inflight = false; ++g_index; }
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        int open = 1;
        if (!ui->begin_window(ui->user, StringView("Dumper###dumper"), &open, 0)) {
            ui->end_window(ui->user); return;
        }
        ui->text(ui->user, StringView(g_status.empty() ? "dumping..." : g_status));
        ui->end_window(ui->user);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.dumper"), StringView("Dumper"), StringView("yandifei"),
        StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
