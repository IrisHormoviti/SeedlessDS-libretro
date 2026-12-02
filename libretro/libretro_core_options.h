#ifndef SEEDLESSDS_LIBRETRO_CORE_OPTIONS_H
#define SEEDLESSDS_LIBRETRO_CORE_OPTIONS_H

#include <stdlib.h>
#include <string.h>

#include <libretro.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maps 1:1 onto SeedlessDS / DraStic config_bits (see core config_unpack_word). */

struct retro_core_option_v2_category option_cats_us[] = {
   {
      "video",
      "Video",
      "Frameskip, 3D quality and screen options."
   },
   {
      "audio",
      "Audio",
      "Sound enable, latency and volume."
   },
   {
      "system",
      "System",
      "Saves, cheats, RTC and cartridge options."
   },
   {
      "advanced",
      "Advanced",
      "Threading, Lua and controller profile."
   },
   {
      "wireless",
      "Wireless",
      "Local multiplayer and Internet access through the HLE Wi-Fi adapter."
   },
   { NULL, NULL, NULL },
};

struct retro_core_option_v2_definition option_defs_us[] = {
   {
      "seedlessds_local_wireless",
      "Local Wireless Multiplayer",
      NULL,
      "Use the frontend's LAN or online multiplayer packet session for DS-DS wireless and Download Play traffic.",
      NULL,
      "wireless",
      {
         { "disabled", "Disabled" },
         { "enabled", "Enabled" },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "seedlessds_local_wireless_transport",
      "Local Wireless Transport",
      NULL,
      "Automatic uses the frontend's netplay session when one is active and otherwise connects SeedlessDS peers directly over TCP (with UDP discovery) on the local network. Libretro Netpacket requires netplay. Direct LAN needs no session setup.",
      NULL,
      "wireless",
      {
         { "auto", "Automatic (Default)" },
         { "netplay", "Libretro Netpacket (Netplay)" },
         { "direct", "Direct LAN (TCP)" },
         { "melonds-lan", "Join melonDS LAN session" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "seedlessds_local_wireless_sync",
      "Local Wireless Sync Mode",
      NULL,
      "Adaptive limits client runahead after successful host acknowledgements. Strict Lockstep uses the full host timing for compatibility. Realtime makes client packet polling non-blocking and caps reply and acknowledgement waits at 50 ms.",
      NULL,
      "wireless",
      {
         { "adaptive", "Adaptive (Default)" },
         { "lockstep", "Strict Lockstep (Compatibility)" },
         { "realtime", "Realtime (50 ms wait)" },
         { NULL, NULL },
      },
      "adaptive"
   },
   {
      "seedlessds_pxi_wm_hle",
      "High-Level Wireless (PXI WM HLE)",
      NULL,
      "Bypass low-level RF slot timing via NitroSDK PXI WM HLE with adaptive DataSharing buffering to eliminate high-latency stutter and desyncs. Auto enables this for Mario Kart DS only.",
      NULL,
      "wireless",
      {
         { "auto", "Auto (MKDS only)" },
         { "enabled", "Enabled (All games)" },
         { "disabled", "Disabled (Low-level 802.11 HLE)" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "seedlessds_pxi_wm_delay_frames",
      "High-Level Wireless DataSharing Delay Frames",
      NULL,
      "Target Port 12 DataSharing buffer depth in frames (16.7ms each). Auto measures RTT and adds jitter headroom; increase on high-latency or jittery Wi-Fi to reduce stutters.",
      NULL,
      "wireless",
      {
         { "auto", "Auto (RTT + jitter headroom)" },
         { "2", "2 frames (min / LAN)" },
         { "3", "3 frames (~50ms)" },
         { "4", "4 frames (~67ms)" },
         { "5", "5 frames (~83ms)" },
         { "6", "6 frames (~100ms)" },
         { "7", "7 frames (~117ms)" },
         { "8", "8 frames (~133ms)" },
         { "10", "10 frames (~167ms, VPN)" },
         { "12", "12 frames (~200ms, high-latency VPN)" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "seedlessds_internet",
      "Internet Access Point",
      NULL,
      "Provide an HLE access point and Rust user-mode NAT for compatible Nintendo WFC games.",
      NULL,
      "wireless",
      {
         { "disabled", "Disabled" },
         { "enabled", "Enabled" },
         { NULL, NULL },
      },
      "disabled"
   },
#ifdef SEEDLESS_GLES_COMPUTE
   {
      "seedlessds_renderer", "3D Renderer (Restart)", NULL,
      "Compute uses OpenGL ES 3.1 for supported native-resolution scenes. Compare renders both paths and logs the first pixel difference.",
      NULL, "video",
      { { "software", "Software" }, { "compute", "GLES compute" },
        { "verify", "Compare compute with software" }, { NULL, NULL } },
      "software"
   },
#endif
   {
      "seedlessds_frameskip_type",
      "Frameskip Type",
      NULL,
      "None disables skipping. Manual skips N of every N+1 frames. Auto skips only when behind, up to N consecutive frames.",
      NULL,
      "video",
      {
         { "none", "None" },
         { "manual", "Manual" },
         { "auto", "Automatic" },
         { NULL, NULL },
      },
      "none"
   },
   {
      "seedlessds_frameskip_value",
      "Frameskip Value",
      NULL,
      "N for manual/automatic frameskip (0–9).",
      NULL,
      "video",
      {
         { "0", NULL }, { "1", NULL }, { "2", NULL }, { "3", NULL },
         { "4", NULL }, { "5", NULL }, { "6", NULL }, { "7", NULL },
         { "8", NULL }, { "9", NULL },
         { NULL, NULL },
      },
      "4"
   },
   {
      "seedlessds_frameskip_safe",
      "Safe Frameskip",
      NULL,
      "Force safer frameskip behaviour for games that glitch with aggressive skipping.",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_resolution",
      "Internal Resolution",
      NULL,
      "Render and present both screens at 1× (256×192 each) or at 2×/3×. Higher values are much heavier on CPU; some frontends must be restarted to resize the window.",
      NULL,
      "video",
      {
         { "1x", "1× (native)" },
         { "2x", "2×" },
         { "3x", "3×" },
         { NULL, NULL },
      },
      "1x"
   },
   {
      "seedlessds_refresh_rate",
      "Refresh Rate (Hz)",
      NULL,
      "Target emulation refresh rate. 0 uses the core default (60 Hz). A host can set this to its panel's exact refresh so the emulated cadence tracks the display instead of drifting against vblank.",
      NULL,
      "video",
      {
         { "0", "Auto (60 Hz)" },
         { NULL, NULL },
      },
      "0"
   },
   {
      "seedlessds_hires_3d",
      "High-Resolution 3D",
      NULL,
      "Render 3D at 2× native resolution and reduce it to the 1× screens. Much heavier on CPU; ignored when Internal Resolution is above 1×.",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_threaded_3d",
      "Multi-threaded 3D",
      NULL,
      "Offload 3D rendering to another thread. Can cause glitches; disable when reporting bugs.",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_disable_edge_marking",
      "Disable Edge Marking",
      NULL,
      "Disable DS 3D edge-marking.",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_fix_main_screen",
      "Keep Main Screen on Top",
      NULL,
      "Always show the main (2D+3D) engine on the top screen. Useful for some 2D Sonic titles.",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_screen_16bit",
      "16-bit Colour",
      NULL,
      "Use 16-bit framebuffer path (lower quality, sometimes faster).",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_show_fps",
      "Show FPS (Core Overlay)",
      NULL,
      "Core-drawn FPS indicator (separate from RetroArch's FPS display).",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_sound",
      "Sound",
      NULL,
      "Enable emulated DS sound.",
      NULL,
      "audio",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "seedlessds_audio_latency",
      "Audio Latency",
      NULL,
      "Native OpenSL buffer size: Low ≈ 1 frame, Medium ≈ 2, High ≈ 4. Libretro frontends control their own audio buffering.",
      NULL,
      "audio",
      {
         { "low", "Low" },
         { "medium", "Medium" },
         { "high", "High" },
         { NULL, NULL },
      },
      "low"
   },
   {
      "seedlessds_audio_volume",
      "Audio Volume",
      NULL,
      "Core output gain level.",
      NULL,
      "audio",
      {
         { "0", "Quiet" },
         { "1", "Normal" },
         { "2", "Loud" },
         { "3", "Max" },
         { NULL, NULL },
      },
      "1"
   },
   {
      "seedlessds_mic_audio_path",
      "Host Mic / Audio Path",
      NULL,
      "Enables the Android host-mic audio path flag (bit26). Keep enabled for normal speaker output.",
      NULL,
      "audio",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "seedlessds_cheats",
      "Enable Cheats",
      NULL,
      "Allow the core cheat engine.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "seedlessds_savestate_extra",
      "Store In-game Saves in Savestates",
      NULL,
      "Embed cartridge save data inside savestates. Can corrupt saves in some games (e.g. Pokémon) if not synced.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_raw_sav",
      "Raw .sav Backup Format (Restart)",
      NULL,
      "Write cartridge saves as raw .sav instead of .dsv.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_rtc_system_time",
      "RTC Uses Host Time",
      NULL,
      "Initialise DS RTC from the host clock.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "seedlessds_ignore_gamecard_limit",
      "Ignore Gamecard Size Limit (Restart)",
      NULL,
      "Try this if a patched ROM fails to load.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_auto_trim",
      "Auto-Trim ROM (Restart)",
      NULL,
      "Only load ROM data up to the length in the header.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_preload_roms",
      "Uncompress / Preload ROMs (Restart)",
      NULL,
      "Unpack compressed games to storage (uses less RAM, slower load).",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "seedlessds_slot2",
      "Slot-2 Device (Restart)",
      NULL,
      "GBA slot / expansion pack behaviour (0=auto).",
      NULL,
      "system",
      {
         { "0", "Auto" },
         { "1", "GBA / Game Pak" },
         { "2", "None / ROM mirror" },
         { "3", "GPIO" },
         { "4", "Mapped both CPUs" },
         { "5", "Rumble / Motion" },
         { NULL, NULL },
      },
      "0"
   },
   {
      "seedlessds_thread_count",
      "3D Raster Thread Count",
      NULL,
      "Software 3D raster participants; the renderer clamps this to available workers.",
      NULL,
      "advanced",
      {
         { "0", "Default" },
         { "1", NULL }, { "2", NULL }, { "3", NULL }, { "4", NULL },
         { "5", NULL }, { "6", NULL }, { "7", NULL }, { "8", NULL },
         { NULL, NULL },
      },
      "8"
   },
   {
      "seedlessds_button_profile",
      "Button Profile",
      NULL,
      "Core input remap profile index (0–7).",
      NULL,
      "advanced",
      {
         { "0", NULL }, { "1", NULL }, { "2", NULL }, { "3", NULL },
         { "4", NULL }, { "5", NULL }, { "6", NULL }, { "7", NULL },
         { NULL, NULL },
      },
      "0"
   },
   {
      "seedlessds_fast_forward_toggle",
      "Fast-Forward Toggle",
      NULL,
      "Press this libretro button combination to toggle fast-forward. Wireless sessions are never accelerated.",
      NULL,
      "advanced",
      {
         { "none", "None" },
         { "l2+r2", "L2 + R2" },
         { "l2", "L2" },
         { "r2", "R2" },
         { "l3", "L3" },
         { "l2+l3", "L2 + L3" },
         { "r2+l3", "R2 + L3" },
         { NULL, NULL },
      },
      "l2+r2"
   },
   {
      "seedlessds_fast_forward_hold",
      "Fast-Forward Hold",
      NULL,
      "Fast-forward while this libretro button combination is held. Wireless sessions are never accelerated.",
      NULL,
      "advanced",
      {
         { "none", "None" },
         { "l2+r2", "L2 + R2" },
         { "l2", "L2" },
         { "r2", "R2" },
         { "l3", "L3" },
         { "l2+l3", "L2 + L3" },
         { "r2+l3", "R2 + L3" },
         { NULL, NULL },
      },
      "none"
   },
   {
      "seedlessds_lua",
      "Enable Lua Scripts",
      NULL,
      "Allow Lua scripting support in the core.",
      NULL,
      "advanced",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   { NULL, NULL, NULL, NULL, NULL, NULL, {{0}}, NULL },
};

struct retro_core_options_v2 options_us = {
   option_cats_us,
   option_defs_us
};

static inline void libretro_set_core_options(retro_environment_t environ_cb,
                                             bool *categories_supported)
{
   unsigned version = 0;

   if (!environ_cb || !categories_supported)
      return;

   *categories_supported = false;

   if (!environ_cb(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version))
      version = 0;

   if (version >= 2) {
      *categories_supported =
         environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &options_us);
      return;
   }

   if (version >= 1) {
      size_t i, num_options = 0;
      struct retro_core_option_definition *v1;

      while (option_defs_us[num_options].key)
         num_options++;

      v1 = (struct retro_core_option_definition *)calloc(
         num_options + 1, sizeof(*v1));
      if (!v1)
         return;

      for (i = 0; i < num_options; i++) {
         struct retro_core_option_value *src = option_defs_us[i].values;
         struct retro_core_option_value *dst = v1[i].values;

         v1[i].key = option_defs_us[i].key;
         v1[i].desc = option_defs_us[i].desc;
         v1[i].info = option_defs_us[i].info;
         v1[i].default_value = option_defs_us[i].default_value;
         while (src->value) {
            dst->value = src->value;
            dst->label = src->label;
            src++;
            dst++;
         }
      }

      environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS, v1);
      free(v1);
      return;
   }

   /* Legacy SET_VARIABLES */
   {
      size_t i, j, num_options = 0, option_index = 0;
      struct retro_variable *variables;
      char **values_buf;

      while (option_defs_us[num_options].key)
         num_options++;

      variables = (struct retro_variable *)calloc(num_options + 1,
                                                  sizeof(*variables));
      values_buf = (char **)calloc(num_options, sizeof(char *));
      if (!variables || !values_buf)
         goto legacy_done;

      for (i = 0; i < num_options; i++) {
         const char *desc = option_defs_us[i].desc;
         const char *def = option_defs_us[i].default_value;
         struct retro_core_option_value *values = option_defs_us[i].values;
         size_t buf_len = 3;
         size_t default_index = 0;
         size_t num_values = 0;

         while (values[num_values].value) {
            if (def && strcmp(values[num_values].value, def) == 0)
               default_index = num_values;
            buf_len += strlen(values[num_values].value);
            num_values++;
         }

         if (!desc || num_values == 0)
            continue;

         buf_len += num_values - 1 + strlen(desc);
         values_buf[i] = (char *)calloc(buf_len, sizeof(char));
         if (!values_buf[i])
            goto legacy_done;

         strcpy(values_buf[i], desc);
         strcat(values_buf[i], "; ");
         strcat(values_buf[i], values[default_index].value);
         for (j = 0; j < num_values; j++) {
            if (j == default_index)
               continue;
            strcat(values_buf[i], "|");
            strcat(values_buf[i], values[j].value);
         }

         variables[option_index].key = option_defs_us[i].key;
         variables[option_index].value = values_buf[i];
         option_index++;
      }

      environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES, variables);

   legacy_done:
      if (values_buf) {
         for (i = 0; i < num_options; i++)
            free(values_buf[i]);
         free(values_buf);
      }
      free(variables);
   }
}

#ifdef __cplusplus
}
#endif

#endif
