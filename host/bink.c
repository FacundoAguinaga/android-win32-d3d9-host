/* binkw32.dll: the Bink 1.x video API, answered without a decoder.
 *
 * Batman: Arkham Asylum creates Bink's shared sound system during startup even
 * when it will play no movie, so an unimplemented BinkOpenDirectSound traps
 * before the game reaches its own code (the port hides .bik files, see
 * port_game_hidden_file). Every open fails cleanly here, which UE3 treats like
 * a missing movie and skips; decoding the movies is open work (readme.md). */
#include "host.h"
#include <string.h>

/* The shared sound system and DirectSound device: no movie sound. */
WINAPI_EXPORT_AS("binkw32.dll", bink_set_sound_system, "_BinkSetSoundSystem@8", 0, 2) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_open_direct_sound, "_BinkOpenDirectSound@4", 0, 1) { return 0; }

/* Opening a movie fails, so the engine takes its missing-movie path. */
WINAPI_EXPORT_AS("binkw32.dll", bink_open, "_BinkOpen@8", 0, 2) { return 0; }

/* Everything below is only reached after a successful open. */
WINAPI_EXPORT_AS("binkw32.dll", bink_close, "_BinkClose@4", 0, 1) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_do_frame, "_BinkDoFrame@4", 0, 1) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_next_frame, "_BinkNextFrame@4", 0, 1) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_wait, "_BinkWait@4", 0, 1) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_should_skip, "_BinkShouldSkip@4", 0, 1) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_pause, "_BinkPause@8", 0, 2) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_goto, "_BinkGoto@12", 0, 3) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_set_io_size, "_BinkSetIOSize@4", 0, 1) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_control_background_io, "_BinkControlBackgroundIO@8", 0, 2) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_set_sound_track, "_BinkSetSoundTrack@8", 0, 2) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_set_volume, "_BinkSetVolume@12", 0, 3) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_set_pan, "_BinkSetPan@12", 0, 3) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_register_frame_buffers, "_BinkRegisterFrameBuffers@8", 0, 2) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_get_frame_buffers_info, "_BinkGetFrameBuffersInfo@8", 0, 2) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_get_realtime, "_BinkGetRealtime@12", 0, 3) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_get_key_frame, "_BinkGetKeyFrame@12", 0, 3) { return 0; }
WINAPI_EXPORT_AS("binkw32.dll", bink_get_summary, "_BinkGetSummary@8", 0, 2)
{
    uint32_t summary = ARG(1);
    if (summary && void_vm_writable(summary, 32)) memset(RECOMP_GUEST_PTR(summary), 0, 32);
    return 0;
}
WINAPI_EXPORT_AS("binkw32.dll", bink_get_rects, "_BinkGetRects@8", 0, 2) { return 0; }
