#include <platform/config.h>
#include <platform/log.h>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace pf
{

namespace
{

const int MaxEntries = 64;
const int MaxKey     = 32;
const int MaxValue   = 256;
const int MaxLine    = 256;

// Every setting the game reads; other keys are reported as unknown.
const char* const Known[] =
{
    // Player settings.
    "widescreen", "hud_widescreen", "menu_widescreen", "button_prompts", "hide_cursor", "digital_gas", "fit_4_3", "frame_rate", "car_reflection_interval", "rear_touch", "front_touch_triggers", "ps2_layout", "skip_movies", "hw_movies", "movie_yuv_format", "movie_flip_v", "movie_software_fallback", "movie_diag_dump", "offline_online", "online_log",
    // Direct boot into a SkipFE race (src/nfsc/main.cpp).
    "boot_race", "boot_track", "boot_opponents", "boot_traffic", "ai_drive",
    // Carbon effects through the port's programs (src/lib/winapi/d3dx9_fx.cpp).
    "carbon_shaders", "carbon_particles", "carbon_bones", "headlights", "widescreen_fov", "debug_headlight", "ucap_technique", "carbon_sky", "carbon_bloom", "bloom_scale", "skip_screen_blur", "world_brightness", "car_brightness", "bone_brightness", "face_brightness", "sky_brightness", "sky_fog_scale", "menu_brightness", "fe_scene_brightness", "gfx_detail", "world_detail", "particles", "crane_fallback", "crane_fallback_min_radius", "missing_lod_min_size", "scenery_big_radius", "scenery_small_radius", "car_reflect_dist", "car_reflect_min_prims", "car_other_reflect_min_prims", "car_reflect_scale", "car_cull_dist", "car_distant_min_prims", "car_mid_min_prims", "native_transforms", "native_mesh_flush", "native_scenery_bvh", "audio_dsp_extra", "auto_input", "debug_carbon_colors", "screenshot_every", "screenshot_from", "screenshot_count",
    // Sampling profiler (src/platform/sampler.cpp, from NFSUG2_VITA).
    "sampler", "sampler_interval_us", "sampler_thread", "sampler_copies",
    // Cores, logs and the benchmark.
    "use_core3", "core3_tasks", "timing_log", "timing_phases", "hitch_log", "hitch_probe_ms", "ref_log", "console_log",
    "benchmark", "benchmark_exit", "benchmark_seconds", "benchmark_laps", "benchmark_opponents", "benchmark_track",
    "benchmark_timing_log", "benchmark_mode", "benchmark_car", "benchmark_driver",
    // Renderer.
    "alpha_draw_order", "skip_unused_alpha_test", "matrices_on_render_thread", "texture_cache_mb", "texture_async",
    "gxm_precomputed", "gxm_lists", "gxm_core2", "gxm_program_list", "cull_swap", "debug_frame_dump", "debug_frame_dump_from",
    "debug_skip_cycle", "debug_skip_from", "debug_watch", "debug_find", "debug_scan", "find_dots", "debug_poke", "pool_log", "debug_texoffset", "debug_evict_buffers", "car_reflections", "road_reflections", "debug_no_yield", "thread_normal", "scenery_scale", "fx_commit_light", "native_check", "native_math", "fast_chunk_unload", "fast_car_load", "fast_track_stream", "track_overflow_mb", "drain_deferred_textures", "drain_deferred_vbs", "car_cache_trim", "city_reserve", "file_log", "load_trace", "race_start_yield", "pump_yield", "pool_fill", "sim_hz", "sim_stabilize", "promote_lo", "promote_hi", "fe_log", "bank_unlocked", "ug2_layout",
    // Native versions of guest code and their shadow compares.
    "bank_native", "shadow_bank", "audio_kernel_check", "audio_max_rate", "audio_write_lead_ms", "audio_paced_step", "audio_duty", "audio_unlocked", "audio_lock_free", "audio_thread_core", "skid_volume", "speaker_eq", "audio_boost", "sampler_mark_section", "sampler_stack", "sampler_frame_marks", "debug_buffer_copies", "quad_upload_extent", "envmap_interval", "timer_native", "fx_commit_cache", "cpu_clock",
    "stream_track_kb", "stream_subpool_kb", "audio_pool_kb", "coll_native", "shadow_coll", "cull_native", "cull_parallel", "shadow_cull",
    "draw_native", "shadow_draw", "flush_native", "flush_async", "flush_async_core", "flush_async_priority",
    "flush_async_frame", "flares_native", "flares_parallel", "shadow_flares",
    "load_native", "shadow_load", "math_native", "shadow_math", "particles_native", "particles_update",
    "particles_parallel", "particles_direct", "shadow_particles", "prep_native", "shadow_prep",
};

bool isKnown(const char* key)
{
    for (const char* known : Known)
    {
        if (strcmp(known, key) == 0)
            return true;
    }
    return false;
}

struct Entry
{
    char key[MaxKey];
    char value[MaxValue];
};

Entry s_entries[MaxEntries];
int   s_count = 0;

const char* find(const char* key)
{
    for (int i = 0; i < s_count; ++i)
    {
        if (strcmp(s_entries[i].key, key) == 0)
            return s_entries[i].value;
    }
    return nullptr;
}

bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Trims spaces and line ends in place; returns the trimmed start.
char* trim(char* text)
{
    while (isSpace(*text))
        text++;
    char* end = text + strlen(text);
    while (end > text && isSpace(end[-1]))
        *--end = 0;
    return text;
}

// Reads one line into line; false at the end of the file. A line longer than the buffer is consumed whole and
// returned as too long.
bool readLine(FILE* file, char* line, int size, bool* tooLong)
{
    if (!fgets(line, size, file))
        return false;
    *tooLong = false;
    if (!strchr(line, '\n') && !feof(file))
    {
        *tooLong = true;
        int c;
        while ((c = fgetc(file)) != EOF && c != '\n')
        {
        }
    }
    return true;
}

}

void Config::load(const char* path)
{
    s_count = 0;
    FILE* file = fopen(path, "rt");
    if (!file)
        return;
    char buffer[MaxLine];
    bool tooLong = false;
    for (int number = 1; readLine(file, buffer, sizeof(buffer), &tooLong); ++number)
    {
        char* line = buffer;
        if (number == 1 && strncmp(line,"\xef\xbb\xbf", 3) == 0)
            line += 3;
        if (tooLong)
        {
            logError("config line %d: longer than %d characters, ignored", number, MaxLine - 2);
            continue;
        }
        line = trim(line);
        if (!line[0] || line[0] == '#')
            continue;
        char* separator = strchr(line, '=');
        if (!separator)
        {
            logError("config line %d: no '=', ignored", number);
            continue;
        }
        *separator = 0;
        const char* key = trim(line);
        const char* value = trim(separator + 1);
        if (!key[0] || strlen(key) >= MaxKey || strlen(value) >= MaxValue)
        {
            logError("config line %d: empty key, key over %d or value over %d characters, ignored", number,
                     MaxKey - 1, MaxValue - 1);
            continue;
        }
        const bool known = isKnown(key);
        if (find(key))
        {
            if (known)
                logError("config line %d: %s repeated, first value kept", number, key);
            continue;
        }
        if (s_count == MaxEntries)
        {
            logError("config line %d: more than %d entries, %s ignored", number, MaxEntries, key);
            continue;
        }
        // Unknown keys are kept too, so that a repeat is not reported again; nothing reads them.
        Entry& entry = s_entries[s_count++];
        strcpy(entry.key, key);
        strcpy(entry.value, value);
        if (known)
            logInfo("config %s=%s", entry.key, entry.value);
        else
            logError("config: unknown setting '%s'", entry.key);
    }
    fclose(file);
}

bool Config::tryGetBool(const char* key, bool* value)
{
    const char* text = find(key);
    if (!text)
        return false;
    static const char* const On[] = { "on", "true", "yes", "1" };
    static const char* const Off[] = { "off", "false", "no", "0" };
    for (int i = 0; i < 4; ++i)
    {
        if (strcasecmp(text, On[i]) == 0 || strcasecmp(text, Off[i]) == 0)
        {
            *value = strcasecmp(text, On[i]) == 0;
            return true;
        }
    }
    logError("config %s=%s is not a boolean (on/off, true/false, yes/no, 1/0), ignored", key, text);
    return false;
}

bool Config::tryGetInt(const char* key, int* value)
{
    const char* text = find(key);
    if (!text)
        return false;
    char* end = nullptr;
    errno = 0;
    const long number = strtol(text, &end, 10);
    if (end == text || *end || errno == ERANGE || number < INT_MIN || number > INT_MAX)
    {
        logError("config %s=%s is not an integer, ignored", key, text);
        return false;
    }
    *value = int(number);
    return true;
}

bool Config::getBool(const char* key, bool defaultValue)
{
    bool value = defaultValue;
    return tryGetBool(key, &value) ? value : defaultValue;
}

int Config::getInt(const char* key, int defaultValue)
{
    int value = defaultValue;
    return tryGetInt(key, &value) ? value : defaultValue;
}

float Config::getFloat(const char* key, float defaultValue, float minValue, float maxValue)
{
    const char* text = find(key);
    if (!text)
        return defaultValue;
    char* end = nullptr;
    const float value = strtof(text, &end);
    if (end == text || *end || !(value >= minValue && value <= maxValue))
        return defaultValue;
    return value;
}

const char* Config::getString(const char* key, const char* defaultValue)
{
    const char* value = find(key);
    return value ? value : defaultValue;
}

int Config::getChoice(const char* key, const char* const* names, int count, int defaultIndex)
{
    const char* text = find(key);
    if (!text)
        return defaultIndex;
    for (int i = 0; i < count; ++i)
    {
        if (strcasecmp(text, names[i]) == 0)
            return i;
    }
    char list[MaxLine] = "";
    for (int i = 0; i < count; ++i)
    {
        if (i)
            strncat(list, "/", sizeof(list) - strlen(list) - 1);
        strncat(list, names[i], sizeof(list) - strlen(list) - 1);
    }
    logError("config %s=%s is not one of %s, %s used", key, text, list, names[defaultIndex]);
    return defaultIndex;
}

}
