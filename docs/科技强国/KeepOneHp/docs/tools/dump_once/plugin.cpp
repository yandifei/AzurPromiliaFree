// One-shot IL2CPP dump helper -- exports the BigWorld namespace with method RVAs
// through the host's cabbird.unity.dump service so later analysis does not depend
// on a stale probe_.txt.
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/unity.h"

#include <atomic>
#include <string>

namespace {
using namespace cabbird::sdk;

const CabbirdCoreServiceV1* g_core{};
const CabbirdUiServiceV1* g_ui{};
const CabbirdUnityDumpServiceV1* g_dump{};
std::atomic_bool g_running{};
std::atomic_bool g_requested{};
std::string g_status;

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }

void Log(const std::string& text) {
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(text));
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** context) {
    if (!host || !context) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *context = nullptr;
    try {
        const Host services(host);
        g_core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        g_dump = services.Query<CabbirdUnityDumpServiceV1>(CABBIRD_UNITY_DUMP_SERVICE_V1_ID).get();
        if (!g_dump || g_dump->struct_size < sizeof(*g_dump) || !g_dump->run || !g_dump->state)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void*) {
    g_running.store(true);
    return Success();
}
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) { g_running.store(false); return Success(); }
void CABBIRD_CALL Unload(void*) { g_core = nullptr; g_ui = nullptr; g_dump = nullptr; }

void CABBIRD_CALL Update(void*, double) {
    if (!g_running.load() || g_requested.exchange(true)) return;
    try {
        const std::wstring path = L"B:\\AzurPromiliaFree\\docs\\科技强国\\.temp\\dump-bigworld.txt";
        CabbirdDumpRequestV1 request{};
        request.struct_size = sizeof(request);
        request.flags = CABBIRD_DUMP_V1_FIELDS | CABBIRD_DUMP_V1_METHODS;
        request.max_classes_per_image = 0;
        request.max_methods_per_class = 0;
        request.image_filter = "Azur";
        request.image_filter_size = 4;
        request.output_path = path.c_str();
        request.output_path_length = static_cast<std::uint32_t>(path.size());
        request.class_filter = "Lens.Gameplay.Modules.BigWorld";
        request.class_filter_size = 28;
        CabbirdDumpResultV1 result{};
        result.struct_size = sizeof(result);
        const auto status = g_dump->run(g_dump->user, &request, &result);
        g_status = "run code=" + std::to_string(status.code) + " state=" + std::to_string(result.state) +
            " classes=" + std::to_string(result.class_count) + " methods=" + std::to_string(result.method_count) +
            " faults=" + std::to_string(result.contained_faults) +
            " inside=" + std::to_string(result.method_rva_inside) +
            " outside=" + std::to_string(result.method_rva_outside);
        Log("[DUMP-ONCE] " + g_status);
    } catch (...) {}
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        const auto title = StringView("Dump Once###dump-once");
        int open = 1;
        if (!ui->begin_window(ui->user, title, &open, 0)) { ui->end_window(ui->user); return; }
        ui->text(ui->user, StringView(g_status.empty() ? "waiting for game tick" : g_status));
        ui->end_window(ui->user);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.dump-once"), StringView("Dump Once"), StringView("yandifei"),
        StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
