#include "frontend.hpp"
#include <util/config-file.h>
#include <algorithm>
#include <mutex>
#include <vector>

// This is the frontend of a separate, private libobs process. These functions
// implement the public OBS frontend API used by the installed official module.
// They have no connection to the user's OBS frontend or scene collection.
namespace {
struct Callback { obs_frontend_event_cb function; void *data; };
std::vector<Callback> callbacks;
std::recursive_mutex mutex;
obs_source_t *current = nullptr;
obs_source_t *transition = nullptr;
config_t *profile = nullptr;
}

obs_source_t *obs_frontend_get_current_scene()
{
    std::lock_guard lock(mutex);
    return obs_source_get_ref(current);
}
void obs_frontend_set_current_scene(obs_source_t *scene)
{
    std::lock_guard lock(mutex);
    auto *previous = current;
    current = obs_source_get_ref(scene);
    obs_source_release(previous);
}
obs_source_t *obs_frontend_get_current_preview_scene() { return obs_frontend_get_current_scene(); }
bool obs_frontend_preview_program_mode_active() { return false; }
obs_source_t *obs_frontend_get_current_transition()
{
    std::lock_guard lock(mutex);
    return obs_source_get_ref(transition);
}
void obs_frontend_set_current_transition(obs_source_t *source)
{
    std::lock_guard lock(mutex);
    auto *previous = transition;
    transition = obs_source_get_ref(source);
    obs_source_release(previous);
}
void obs_frontend_get_transitions(obs_frontend_source_list *sources)
{
    auto *source = obs_frontend_get_current_transition();
    if (source) da_push_back(sources->sources, &source);
}
obs_output_t *obs_frontend_get_streaming_output() { return nullptr; }
config_t *obs_frontend_get_profile_config()
{
    std::lock_guard lock(mutex);
    if (!profile) {
        profile = config_create(nullptr);
        if (profile) config_set_int(profile, "AdvOut", "TrackIndex", 1);
    }
    return profile;
}
void obs_frontend_add_tools_menu_item(const char *, obs_frontend_cb, void *) {}
void obs_frontend_add_event_callback(obs_frontend_event_cb callback, void *data)
{
    std::lock_guard lock(mutex);
    callbacks.push_back({callback, data});
}
void obs_frontend_remove_event_callback(obs_frontend_event_cb callback, void *data)
{
    std::lock_guard lock(mutex);
    std::erase_if(callbacks, [=](const Callback &entry) { return entry.function == callback && entry.data == data; });
}
void livehime_rtc_frontend_event(obs_frontend_event event)
{
    std::vector<Callback> snapshot;
    { std::lock_guard lock(mutex); snapshot = callbacks; }
    for (const auto &callback : snapshot) callback.function(event, callback.data);
}
void livehime_rtc_frontend_clear()
{
    std::lock_guard lock(mutex);
    obs_source_release(current); current = nullptr;
    obs_source_release(transition); transition = nullptr;
    if (profile) config_close(profile);
    profile = nullptr;
}
