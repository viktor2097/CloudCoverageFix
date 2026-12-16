// Live toggle build. Keeps the original PSO intact and builds a
// second, verified PSO only for each matched cloud or cloud-shadow pipeline.
#include "patch.hpp"
#include <imgui.h>
#include <reshade.hpp>
#include <atomic>
#include <new>

namespace {
using namespace reshade::api;
using reshade::addon_event;
using reshade::log::level;
using reshade::log::message;
using Count = unsigned long long;

struct Pass {
    ccf::Replacement patch;
    std::atomic<unsigned> live{0};
    std::atomic<Count> last_bound{0};
    std::atomic<bool> failed{false};
};
Pass sky, shadows;

// Odd epochs request the correction. Each change applies to both passes.
// Report each pass separately as the game binds it.
std::atomic<Count> mode{1};

struct Pair {
    device *owner;
    pipeline original;
    pipeline corrected;
    Pass *pass;
    Pair *next;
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
        auto &pass = compute ? sky : shadows;
        if (!shader->code || shader->code_size < ccf::word(pass.patch.delta,4) ||
            shader->code_size > 1024*1024) continue;
        bool first = false;
        const auto bin = pass.patch.lookup(
            ccf::View(static_cast<const char *>(shader->code),shader->code_size),
            compute ? ccf::Pass::Sky : ccf::Pass::Shadow,first);
        if (bin.empty()) continue;

        // Only edit local copies. OFF uses the PSO created by the game itself.
        pipeline_subobject clone[128];
        for (uint32_t k=0; k<count; ++k) clone[k] = parts[k];
        shader_desc corrected = *shader;
        corrected.code = bin.data();
        corrected.code_size = bin.size();
        clone[i].data = &corrected;
        pipeline other{};
        if (!dev->create_pipeline(layout,count,clone,&other) || !other.handle) {
            report_failure(pass);
            return;
        }
        auto *item = new(std::nothrow) Pair{dev,original,other,&pass,nullptr};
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
        } else if (first) {
            message(level::info,compute ?
                "Comparison ready for sky. Both pipelines available." :
                "Comparison ready for cloud shadows. Both pipelines available.");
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
        const bool changed = epoch < selected;
        const bool is_sky = p->pass == &sky;
        ReleaseSRWLockShared(&table_lock);
        if (changed) {
            if (is_sky)
                message(level::info,(selected & 1) ? "Sky bound: fixed." : "Sky bound: original.");
            else
                message(level::info,(selected & 1) ? "Cloud shadows bound: fixed." : "Cloud shadows bound: original.");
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
    if (!GetModuleHandleW(L"OblivionRemastered-Win64-Shipping.exe")) return false;
    sky.patch.delta=ccf::resource(addon,101);
    shadows.patch.delta=ccf::resource(addon,102);
    if (!ccf::valid_delta(sky.patch.delta) || !ccf::valid_delta(shadows.patch.delta)) return false;
    if (!reshade::register_addon(addon,rs)) return false;
    reshade::register_event<addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<addon_event::bind_pipeline>(on_bind);
    reshade::register_overlay(nullptr,settings);
    message(level::info,"Cloud fix enabled. Use Apply cloud fix in the ReShade Add-ons tab for live comparisons.");
    return true;
}
extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon,HMODULE rs) {
    reshade::unregister_overlay(nullptr,settings);
    reshade::unregister_event<addon_event::bind_pipeline>(on_bind);
    reshade::unregister_event<addon_event::init_pipeline>(on_init_pipeline);
    reshade::unregister_event<addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::unregister_event<addon_event::destroy_device>(on_destroy_device);
    retire(nullptr,{});
    reshade::unregister_addon(addon,rs);
}
