// Live toggle build. Keeps the original PSO intact and builds a
// second, verified PSO only for each matched cloud or cloud-shadow pipeline.
#include "patch.hpp"
#include <imgui.h>
#include <reshade.hpp>
#include <atomic>
#include <new>
#include <cstdio>
#include <string_view>

namespace {
using namespace reshade::api;
using reshade::addon_event;
using reshade::log::level;
using reshade::log::message;
using Count = unsigned long long;

struct Pass {
    std::atomic<unsigned> live{0};
    std::atomic<Count> last_bound{0};
    std::atomic<bool> failed{false};
};
Pass sky, shadows;
ccf::Table patches;

// ReShade can initialize the same loaded add-on again after a device restart.
SRWLOCK lifecycle_lock = SRWLOCK_INIT;
struct LifecycleLock {
    LifecycleLock() { AcquireSRWLockExclusive(&lifecycle_lock); }
    ~LifecycleLock() { ReleaseSRWLockExclusive(&lifecycle_lock); }
};
HMODULE active_addon = nullptr, active_host = nullptr;

bool same_name(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() &&
        CompareStringOrdinal(a.data(),static_cast<int>(a.size()),
                             b.data(),static_cast<int>(b.size()),TRUE) == CSTR_EQUAL;
}

bool game_host() noexcept {
    // Identify the main image directly, even if a named module lookup fails.
    const HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return false;
    constexpr DWORD capacity = 32768;
    std::unique_ptr<wchar_t[]> path(new(std::nothrow) wchar_t[capacity]);
    if (!path) return false;
    const DWORD n = GetModuleFileNameW(exe,path.get(),capacity);
    if (!n || n >= capacity) return false;
    const std::wstring_view full(path.get(),n);
    const auto slash = full.find_last_of(L"\\/");
    if (slash == full.npos) return false;
    const auto name = full.substr(slash+1);
    if (same_name(name,L"OblivionRemastered-Win64-Shipping.exe") ||
        same_name(name,L"OblivionRemastered-WinGDK-Shipping.exe")) return true;

    // Renamed Win64 binary: require both the game layout and its package index.
    // Every shader still has to pass the DXIL and SHA-256 checks in Table::lookup.
    constexpr std::wstring_view dir = L"\\OblivionRemastered\\Binaries\\Win64";
    if (slash < dir.size() || !same_name(full.substr(slash-dir.size(),dir.size()),dir))
        return false;
    constexpr wchar_t index[] = L"\\Content\\Paks\\OblivionRemastered-Windows.utoc";
    constexpr std::wstring_view subdir = L"\\Binaries\\Win64";
    const auto root = slash - subdir.size();
    if (root + _countof(index) > capacity) return false;
    std::memcpy(path.get()+root,index,sizeof(index));
    const auto attrs = GetFileAttributesW(path.get());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool init_error(HMODULE rs, const char *reason) noexcept {
    // Logging through the SDK requires successful registration first.
    const auto log = reinterpret_cast<void(*)(void *,int,const char *)>(
        GetProcAddress(rs,"ReShadeLogMessage"));
    if (log) log(nullptr,static_cast<int>(level::error),reason);
    return false;
}

// Odd epochs request the correction. Each change applies to both passes.
// Report each pass separately as the game binds it.
std::atomic<Count> mode{1};

struct Pair {
    device *owner;
    pipeline original;
    pipeline corrected;
    Pass *pass;
    Pair *next;
    Count key;
    std::atomic<Count> seen{0};
};
SRWLOCK table_lock = SRWLOCK_INIT;
Pair *pairs = nullptr;
std::atomic<unsigned> occupancy[512]{};
size_t bucket(pipeline p) noexcept {
    return static_cast<size_t>(((p.handle >> 5) ^ (p.handle >> 17)) & 511);
}

void report_failure(Pass &pass) noexcept {
    if (!pass.failed.exchange(true))
        message(level::warning, &pass == &sky ?
            "Could not create corrected sky pipeline. Keeping original." :
            "Could not create corrected cloud shadow pipeline. Keeping original.");
}

void on_init_pipeline(device *dev, pipeline_layout layout, uint32_t count,
                      const pipeline_subobject *parts, pipeline original) noexcept {
    if (!dev || !parts || !original.handle || !layout.handle || count > 128 ||
        dev->get_api() != device_api::d3d12) return;
    for (uint32_t i=0; i<count; ++i) {
        const auto &s = parts[i];
        const bool compute = s.type == pipeline_subobject_type::compute_shader;
        if ((!compute && s.type != pipeline_subobject_type::pixel_shader) ||
            s.count != 1 || !s.data) continue;
        const auto *shader = static_cast<const shader_desc *>(s.data);
        if (!shader->code || shader->code_size > 1024*1024) continue;
        ccf::Change change;
        const ccf::View input(static_cast<const char*>(shader->code),shader->code_size);
        if (!patches.lookup(input,compute,change)) continue;
        auto &pass = change.rule.pass==ccf::Pass::Shadow ? shadows : sky;

        // Only edit local copies. OFF uses the PSO created by the game itself.
        pipeline_subobject clone[128];
        for (uint32_t k=0; k<count; ++k) clone[k] = parts[k];
        shader_desc corrected = *shader;
        corrected.code = change.data.get();
        corrected.code_size = change.size;
        clone[i].data = &corrected;
        pipeline other{};
        if (!dev->create_pipeline(layout,count,clone,&other) || !other.handle) {
            report_failure(pass);
            return;
        }
        auto *item = new(std::nothrow) Pair{dev,original,other,&pass,nullptr,change.rule.key};
        if (!item || other.handle == original.handle) {
            dev->destroy_pipeline(other);
            delete item;
            report_failure(pass);
            return;
        }

        AcquireSRWLockExclusive(&table_lock);
        Pair *prev = pairs;
        while (prev && prev->original.handle != original.handle) prev = prev->next;
        if (!prev) {
            item->next = pairs;
            pairs = item;
            ++pass.live;
            ++occupancy[bucket(original)];
        }
        ReleaseSRWLockExclusive(&table_lock);
        if (prev) {
            dev->destroy_pipeline(other);
            delete item;
        }
        return;
    }
}

void retire(device *owner, pipeline original) noexcept {
    Pair *removed = nullptr;
    AcquireSRWLockExclusive(&table_lock);
    for (Pair **pos=&pairs; *pos;) {
        Pair *p = *pos;
        if ((!owner || p->owner == owner) &&
            (!original.handle || p->original.handle == original.handle)) {
            *pos = p->next;
            --occupancy[bucket(p->original)];
            if (--p->pass->live == 0) p->pass->last_bound.store(0);
            p->next = removed;
            removed = p;
        } else {
            pos = &p->next;
        }
    }
    ReleaseSRWLockExclusive(&table_lock);
    // Never hold the table lock across destruction callbacks.
    while (removed) {
        Pair *p = removed;
        removed = p->next;
        p->owner->destroy_pipeline(p->corrected);
        delete p;
    }
}
void on_destroy_pipeline(device *dev,pipeline original) noexcept {
    if (original.handle && occupancy[bucket(original)].load(std::memory_order_acquire))
        retire(dev,original);
}
void on_destroy_device(device *dev) noexcept { retire(dev,{}); }

void on_bind(command_list *cmd,pipeline_stage stages,pipeline original) noexcept {
    if (!original.handle || !occupancy[bucket(original)].load(std::memory_order_acquire) ||
        stages == pipeline_stage::all_ray_tracing || !cmd) return;
    AcquireSRWLockShared(&table_lock);
    for (auto *p=pairs; p; p=p->next) {
        if (p->original.handle != original.handle || p->owner != cmd->get_device()) continue;
        const Count selected = mode.load();
        if (selected & 1) cmd->bind_pipeline(pipeline_stage::all,p->corrected);
        // An older render thread may finish after a subsequent switch.
        auto epoch = p->pass->last_bound.load();
        while (epoch < selected && !p->pass->last_bound.compare_exchange_weak(epoch,selected)) {}
        // A sky permutation can change with the lighting or render mode.
        // Log the first actual use of each variant after every toggle.
        epoch=p->seen.load();
        while (epoch < selected && !p->seen.compare_exchange_weak(epoch,selected)) {}
        const bool changed=epoch<selected;
        const Count key=p->key;
        const bool is_sky=p->pass==&sky;
        ReleaseSRWLockShared(&table_lock);
        if (changed) {
            char line[128];
            std::snprintf(line,sizeof(line),"%s bound: %s (%016llX).",
                          is_sky ? "Sky" : "Cloud shadows",
                          (selected & 1) ? "fixed" : "original",key);
            message(level::info,line);
        }
        return;
    }
    ReleaseSRWLockShared(&table_lock);
}

const char *state(const Pass &pass,Count selected) noexcept {
    if (pass.failed.load()) return "unavailable";
    if (!pass.live.load()) return "waiting for shader";
    if (pass.last_bound.load() != selected) return "waiting for next frame";
    return (selected & 1) ? "fixed" : "original";
}

void settings(effect_runtime *) {
    bool enabled = (mode.load() & 1) != 0;
    if (ImGui::Checkbox("Apply cloud fix",&enabled)) {
        const auto requested = ++mode;
        message(level::info, (requested & 1) ?
            "Apply cloud fix checked. Requested corrected shaders." :
            "Apply cloud fix unchecked. Requested original shaders.");
    }
    const auto selected = mode.load();
    ImGui::Spacing();
    ImGui::Text("Sky: %s",state(sky,selected));
    ImGui::Text("Cloud shadows: %s",state(shadows,selected));
    ImGui::TextDisabled("The fix starts on each time you launch the game.");
}
} // namespace

extern "C" __declspec(dllexport) const char *NAME = "Oblivion Cloud Coverage Fix";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Use Apply cloud fix below to compare clouds and shadows without restarting.";
extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon,HMODULE rs) {
    if (!addon || !rs) return false;
    LifecycleLock lock;
    if (active_addon) return addon == active_addon && rs == active_host;
    if (!game_host())
        return init_error(rs,"CloudCoverageFix: could not identify Oblivion Remastered as the running game.");
    if (!patches.load(ccf::resource(addon,101)))
        return init_error(rs,"CloudCoverageFix: missing or invalid shader patch table.");
    // The SDK registers before checking ImGui. Check first so an unsupported
    // overlay cannot leave a partial registration behind on a failed init.
    const auto imgui = reinterpret_cast<const void *(*)(uint32_t)>(
        GetProcAddress(rs,"ReShadeGetImGuiFunctionTable"));
    if (!imgui || !imgui(IMGUI_VERSION_NUM))
        return init_error(rs,"CloudCoverageFix: incompatible ReShade ImGui interface.");
    if (!reshade::register_addon(addon,rs))
        return init_error(rs,"CloudCoverageFix: ReShade registration failed.");
    mode.store(1);
    sky.failed.store(false);
    shadows.failed.store(false);
    sky.last_bound.store(0);
    shadows.last_bound.store(0);
    reshade::register_event<addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<addon_event::bind_pipeline>(on_bind);
    reshade::register_overlay(nullptr,settings);
    active_addon = addon;
    active_host = rs;
    message(level::info,"Cloud fix enabled. Use Apply cloud fix in the ReShade Add-ons tab for live comparisons.");
    return true;
}
extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon,HMODULE rs) {
    LifecycleLock lock;
    if (!active_addon || addon != active_addon || rs != active_host) return;
    reshade::unregister_overlay(nullptr,settings);
    reshade::unregister_event<addon_event::bind_pipeline>(on_bind);
    reshade::unregister_event<addon_event::init_pipeline>(on_init_pipeline);
    reshade::unregister_event<addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::unregister_event<addon_event::destroy_device>(on_destroy_device);
    retire(nullptr,{});
    reshade::unregister_addon(addon,rs);
    active_addon = active_host = nullptr;
}
