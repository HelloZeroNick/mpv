/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdbool.h>

#include "core.h"
#include "mpv_talloc.h"

#include "common/common.h"
#include "common/msg.h"
#include "common/playlist.h"
#include "osdep/timer.h"

// Retry of a failed output initialisation.
//
// mpv treats a failed AO or VO initialisation as final: the track is deselected
// and the chain is torn down, and nothing ever tries again. That is the right
// call for a local file on a machine whose audio device is genuinely gone, but
// on a mobile platform the usual causes are transient -- the app lost audio
// focus while in the background, the surface was not sized yet, the service
// refused the request because the process was frozen. In all of those cases the
// same initialisation succeeds a moment later.
//
// The retry below is bounded and backs off, and it re-runs exactly the
// selection path a user-driven track switch takes, so a successful attempt
// produces a fully working output rather than a partial one.

// First retry delay. Long enough that a transient failure during startup has
// settled, short enough that the user does not notice the gap.
#define RECOVER_FIRST_DELAY 1.0
// Ceiling for the delay between attempts. A failed output is retried at this
// rate for as long as the file is open, because the conditions that break it
// (background freeze, focus takeover) last minutes rather than seconds. The
// cost of an attempt is one driver probe, which is negligible.
#define RECOVER_MAX_DELAY 30.0
// Attempts before the delay stops doubling.
#define RECOVER_BACKOFF_STEPS 5

// Delay before the next attempt, given how many have already run.
static double recovery_delay(int attempts)
{
    double delay = RECOVER_FIRST_DELAY;
    for (int n = 1; n < attempts && n < RECOVER_BACKOFF_STEPS; n++)
        delay *= 2.0;
    return delay > RECOVER_MAX_DELAY ? RECOVER_MAX_DELAY : delay;
}

// Forgets a pending retry and its backoff.
static void reset_recovery(double *at, int *attempts)
{
    *at = 0;
    *attempts = 0;
}

// Arms a retry for the given stream type.
//
// Called both when an initialisation fails and after each failed attempt. A
// pending retry is never re-armed, so the delay cannot be pushed back by
// unrelated playloop iterations.
void schedule_recovery(struct MPContext *mpctx, enum stream_type type)
{
    double *at = type == STREAM_AUDIO ? &mpctx->recover_audio_at
                                      : &mpctx->recover_video_at;
    int *attempts = type == STREAM_AUDIO ? &mpctx->recover_audio_attempts
                                         : &mpctx->recover_video_attempts;
    if (*at > 0)
        return;
    *at = mp_time_sec() + recovery_delay(*attempts);
    // Without this the playloop would sleep indefinitely (nothing else is
    // happening: the output that would wake it is exactly what is broken).
    mp_set_timeout(mpctx, recovery_delay(*attempts));
}

// Whether a retry of [type] should run now.
//
// A failed initialisation deselects the track, so a recovery has to re-select
// it; the checks below therefore look at the media's tracks rather than at
// current_track, which is exactly what was cleared.
static bool recovery_worth_trying(struct MPContext *mpctx, enum stream_type type)
{
    // Two recovery modes, depending on where the failure left us:
    //
    // * playback still initialised (chain torn down, track deselected, but the
    //   file is open): re-select the track, which re-creates the chain.
    // * playback no longer initialised -- a keep-open end of file fully tears
    //   the file down and returns to the idle loop, where run_playloop() does
    //   not run. Then the only recovery is to reopen the file, handled by
    //   recover_idle_reopen() instead of this path.
    if (mpctx->playback_initialized && mpctx->demuxer) {
        if (mpctx->opts->stream_id[0][type] == -2)
            return false;
        bool have_stream = false;
        for (int n = 0; n < mpctx->num_tracks; n++) {
            struct track *track = mpctx->tracks[n];
            if (track->type == type && track->stream) {
                have_stream = true;
                break;
            }
        }
        return have_stream;
    }
    return false;
}

// Whether the file reached its end and was fully torn down. In that state
// recover_audio_output()/recover_video_output() have nothing to act on, but the
// current playlist entry is still known, so reopening the file is the only
// recovery that exists.
static bool idle_reopen_wanted(struct MPContext *mpctx)
{
    return mpctx->playback_initialized || !mpctx->demuxer || mpctx->stop_play
               ? false
               : !!(mpctx->playlist && mpctx->playlist->current);
}

static bool run_recovery(struct MPContext *mpctx, enum stream_type type)
{
    double *at = type == STREAM_AUDIO ? &mpctx->recover_audio_at
                                      : &mpctx->recover_video_at;
    int *attempts = type == STREAM_AUDIO ? &mpctx->recover_audio_attempts
                                         : &mpctx->recover_video_attempts;
    bool *busy = type == STREAM_AUDIO ? &mpctx->recover_audio_busy
                                      : &mpctx->recover_video_busy;

    if (*at <= 0 || *busy || mp_time_sec() < *at)
        return false;

    if (!recovery_worth_trying(mpctx, type)) {
        reset_recovery(at, attempts);
        return false;
    }

    *at = 0;
    *attempts += 1;
    *busy = true;

    const char *name = type == STREAM_AUDIO ? "audio" : "video";
    MP_WARN(mpctx, "Retrying %s output initialization (attempt %d).\n",
            name, *attempts);

    // Re-select the default track of this type, which is the same entry point a
    // user-driven track switch takes: it re-creates the chain and its decoder
    // from scratch.
    //
    // Re-selecting is necessary because a failed initialisation *deselects* the
    // track; there is no other state to repair. It is also why writing the
    // "auto" option from outside cannot do this: that option already holds the
    // value "auto" after the failure, and the option layer ignores writes that
    // do not change the value, so the track would stay dropped forever.
    //
    // No FLAG_MARK_SELECTION: this is not a user choice, so the selection must
    // stay "auto" in the options. Marking it would pin the track for the rest
    // of the session and stop a later file from picking its own default.
    struct track *track = select_default_track(mpctx, 0, type);
    if (track)
        mp_switch_track_n(mpctx, 0, type, track, 0);

    *busy = false;

    // Whether the attempt worked is deliberately not decided here. For video,
    // reinit_video_chain() either built the chain or failed outright. For
    // audio, reinit_audio_chain() only re-creates the chain -- the output itself
    // is opened later, from fill_audio_out_buffers() once a frame arrives -- so
    // a chain existing says nothing about the open having succeeded. Testing it
    // here would clear the backoff right before the real failure and reset the
    // attempt counter with it, turning the retry into a busy loop.
    //
    // Instead: a failure inside the attempt goes through error_on_track(), which
    // arms the next retry; an attempt that genuinely worked is confirmed by
    // note_output_healthy(). The only gap is a failure path that does none of
    // those, so re-arm when no chain exists at all.
    bool chain_exists =
        type == STREAM_AUDIO ? !!mpctx->ao_chain : !!mpctx->vo_chain;
    if (!chain_exists)
        schedule_recovery(mpctx, type);

    mp_wakeup_core(mpctx);
    return true;
}

// Forgets the backoff once an output has demonstrably worked.
//
// Called by the core when it starts feeding an output that is up, so a later
// unrelated outage in the same file is retried immediately instead of waiting
// out a delay earned by an earlier one.
void note_output_healthy(struct MPContext *mpctx, enum stream_type type)
{
    // The attempt counter is reset even when no retry is pending: a recovery
    // that succeeded leaves it raised, and the next outage in the same file
    // would otherwise start from a long delay instead of from the first one.
    if (type == STREAM_AUDIO) {
        if (!mpctx->ao_chain)
            return;
        if (mpctx->recover_audio_at > 0 || mpctx->recover_audio_attempts > 0)
            MP_WARN(mpctx, "Audio output recovered.\n");
        reset_recovery(&mpctx->recover_audio_at,
                       &mpctx->recover_audio_attempts);
    } else {
        if (!mpctx->vo_chain)
            return;
        if (mpctx->recover_video_at > 0 || mpctx->recover_video_attempts > 0)
            MP_WARN(mpctx, "Video output recovered.\n");
        reset_recovery(&mpctx->recover_video_at,
                       &mpctx->recover_video_attempts);
    }
}

// A keep-open end of file tears the whole file down and leaves the player in
// the idle loop, where run_playloop() does not run. The only recovery there is
// to reopen the current entry: the demuxer and both chains are gone, so there
// is no chain left to rebuild.
//
// Reopening is gated on a pending retry so it only happens when an earlier
// output failure was the reason the file ended, and it backs off like every
// other recovery. Resetting the counter afterwards matches what a successful
// in-playback recovery does.
static void recover_idle_reopen(struct MPContext *mpctx)
{
    if (mpctx->recover_audio_at <= 0 && mpctx->recover_video_at <= 0)
        return;
    if (!idle_reopen_wanted(mpctx))
        return;

    double at = MPMAX(mpctx->recover_audio_at, mpctx->recover_video_at);
    if (mp_time_sec() < at)
        return;

    struct playlist_entry *entry = mpctx->playlist->current;
    if (!entry || !entry->filename)
        return;

    int attempts = MPMAX(mpctx->recover_audio_attempts,
                         mpctx->recover_video_attempts);
    MP_WARN(mpctx, "Reopening the current file to retry output initialisation "
            "(attempt %d).\n", attempts + 1);

    // Keep the attempt counters: the next failure arms its retry from them, so
    // a permanently broken output backs off to the 30s ceiling instead of
    // reopening the file every second forever. Only the timestamps are cleared,
    // because the next failure re-arms from scratch.
    reset_recovery(&mpctx->recover_audio_at, &mpctx->recover_audio_attempts);
    reset_recovery(&mpctx->recover_video_at, &mpctx->recover_video_attempts);
    mpctx->recover_audio_attempts = attempts;
    mpctx->recover_video_attempts = attempts;

    mp_set_playlist_entry(mpctx, entry);
}

bool recover_audio_output(struct MPContext *mpctx)
{
    return run_recovery(mpctx, STREAM_AUDIO);
}

bool recover_video_output(struct MPContext *mpctx)
{
    return run_recovery(mpctx, STREAM_VIDEO);
}