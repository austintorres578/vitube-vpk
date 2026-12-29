/* ViTube — HD over SABR, YouTube's own streaming protocol.
 *
 * The signed-in TV client gets its HD formats without URLs: the player
 * response names one "server ABR" URL instead, and media comes back from
 * POSTing a protobuf request to it (VideoPlaybackAbrRequest: which formats,
 * where playback is, what the client already holds) as a UMP stream of
 * typed parts carrying whole MP4 fragments. Field numbers and the request
 * flow follow LuanRT's googlevideo (MIT), and were checked against the live
 * server from a PC on 2026-12-29: one request at position 0 returned the
 * init segments and the first 20 seconds of 720p H.264 and AAC; follow-ups
 * that reported what was already held got exactly the segments after it.
 *
 * What the server sends for one format is the original MP4 file, piece by
 * piece: its init segment is the file's first bytes (ftyp, moov and a sidx
 * covering the whole file) and each media segment is the byte range the
 * sidx gives it (measured: sizes identical). So each format is offered to
 * the decoder as an ordinary seekable file of its real size, and a read is
 * answered from the segment that holds that offset. A worker thread keeps
 * the segments ahead of both cursors coming, and asks the server for a new
 * position when a cursor jumps (a seek). */
#ifndef VITUBE_MEDIA_SABR_H
#define VITUBE_MEDIA_SABR_H

#include "media/vita_decoder.h"
#include "yt/model.h"

typedef struct VtSabrSession VtSabrSession;

/* Starts a session for info's video, info->video[video_index] with
 * info->audio, and waits until both formats are initialised and their
 * first media has arrived. NULL on failure, the reason in the log and in
 * vt_sabr_last_error(). Blocking; *cancel = 1 aborts. */
VtSabrSession *vt_sabr_open(const yt_sabr_t *info, int video_index,
                            volatile int *cancel);
/* After the decoder that read from it is destroyed. */
void vt_sabr_close(VtSabrSession *session);

/* The decoder's source for the video (audio = 0) or audio file. */
VtDecoderStreamFactory vt_sabr_factory(VtSabrSession *session, int audio);
/* The flag the decoder's reads give up on (see player_source_repoint_cancel). */
void vt_sabr_set_cancel(VtSabrSession *session, volatile int *cancel);
void vt_sabr_video_size(const VtSabrSession *session, int *width, int *height,
                        int *fps);

const char *vt_sabr_last_error(void);

/* Whether HD over SABR is worth starting. Not yet: without a proof-of-origin
 * token the server serves only the first minute of a video (stream
 * protection status 2, then 3 at about 60 s of media time, measured on the
 * console and from a PC on 2026-12-29; a fresh player response does not
 * reset it). Until the app can mint one, HD on the SABR route stays off and
 * the 360p link plays instead. */
int vt_sabr_hd_available(void);

#endif
