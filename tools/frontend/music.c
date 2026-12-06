/* See music.h. */
#include "music.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pce/disc.h"   /* disc_fopen: paths in UTF-8 */
#include "pce/pce.h"

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"

#define OUT_RATE 44100
#define MAX_TRACK 99
static const char *const EXTS[] = {"ogg", "mp3", "flac", "wav"};
#define N_EXTS (int)(sizeof EXTS / sizeof EXTS[0])

/* ---- one file ---------------------------------------------------------------------------- */

enum { DEC_NONE, DEC_OGG, DEC_MP3, DEC_FLAC, DEC_WAV };

typedef struct Decoder {
    int kind;
    FILE *f;
    stb_vorbis *ogg;
    drmp3 mp3;
    drmp3_seek_point *mp3_seek;
    drflac *flac;
    drwav wav;
    int channels, rate;
    uint64_t length;                 /* frames (0: not known) */
    uint64_t loop_start, loop_end;   /* frames; loop_end 0: the file's end */
    uint64_t loop_length;            /* (LOOPLENGTH, while the tags are read) */
    uint64_t at;                     /* the next frame read */
    bool ended;                      /* read past its end, not looping */
} Decoder;

/* the file through stdio, for dr_libs */
static size_t cb_read(void *u, void *out, size_t n) { return fread(out, 1, n, (FILE *)u); }
static int cb_origin(int o) { return o == 0 ? SEEK_SET : o == 1 ? SEEK_CUR : SEEK_END; }
static drmp3_bool32 mp3_seek(void *u, int off, drmp3_seek_origin o) { return fseek((FILE *)u, off, cb_origin((int)o)) == 0; }
static drmp3_bool32 mp3_tell(void *u, drmp3_int64 *at) { *at = ftell((FILE *)u); return *at >= 0; }
/* (dr_flac gives every callback the same pointer: the decoder, for its loop tags too) */
static size_t flac_read(void *u, void *out, size_t n) { return fread(out, 1, n, ((Decoder *)u)->f); }
static drflac_bool32 flac_seek(void *u, int off, drflac_seek_origin o) { return fseek(((Decoder *)u)->f, off, cb_origin((int)o)) == 0; }
static drflac_bool32 flac_tell(void *u, drflac_int64 *at) { *at = ftell(((Decoder *)u)->f); return *at >= 0; }
static drwav_bool32 wav_seek(void *u, int off, drwav_seek_origin o) { return fseek((FILE *)u, off, cb_origin((int)o)) == 0; }
static drwav_bool32 wav_tell(void *u, drwav_int64 *at) { *at = ftell((FILE *)u); return *at >= 0; }

/* LOOPSTART / LOOPLENGTH / LOOPEND (samples) from one "NAME=value" comment */
static void loop_tag(Decoder *d, const char *c, int len)
{
    char buf[64];
    if (len <= 0 || len >= (int)sizeof buf) return;
    memcpy(buf, c, (size_t)len);
    buf[len] = 0;
    char *eq = strchr(buf, '=');
    if (!eq) return;
    *eq = 0;
    uint64_t v = strtoull(eq + 1, NULL, 10);
    for (char *s = buf; *s; s++)
        if (*s >= 'a' && *s <= 'z') *s = (char)(*s - 32);
    if (!strcmp(buf, "LOOPSTART")) d->loop_start = v;
    else if (!strcmp(buf, "LOOPEND")) d->loop_end = v;
    else if (!strcmp(buf, "LOOPLENGTH")) d->loop_length = v;
}

static void flac_meta(void *u, drflac_metadata *m)
{
    Decoder *d = u;
    if (m->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount, m->data.vorbis_comment.pComments);
    const char *c;
    drflac_uint32 len;
    while ((c = drflac_next_vorbis_comment(&it, &len)) != NULL) loop_tag(d, c, (int)len);
}

static void dec_close(Decoder *d)
{
    switch (d->kind) {
    case DEC_OGG: stb_vorbis_close(d->ogg); d->f = NULL; break;   /* (closes the file) */
    case DEC_MP3: drmp3_uninit(&d->mp3); free(d->mp3_seek); break;
    case DEC_FLAC: drflac_close(d->flac); break;
    case DEC_WAV: drwav_uninit(&d->wav); break;
    default: break;
    }
    if (d->f) fclose(d->f);
    memset(d, 0, sizeof *d);
}

static bool dec_open(Decoder *d, const char *path, int kind)
{
    memset(d, 0, sizeof *d);
    d->f = disc_fopen(path, "rb");
    if (!d->f) return false;
    switch (kind) {
    case DEC_OGG: {
        int err = 0;
        d->ogg = stb_vorbis_open_file(d->f, 1, &err, NULL);
        if (!d->ogg) break;
        d->kind = DEC_OGG;
        stb_vorbis_info in = stb_vorbis_get_info(d->ogg);
        d->channels = in.channels;
        d->rate = (int)in.sample_rate;
        d->length = stb_vorbis_stream_length_in_samples(d->ogg);
        stb_vorbis_comment c = stb_vorbis_get_comment(d->ogg);
        for (int i = 0; i < c.comment_list_length; i++) loop_tag(d, c.comment_list[i], (int)strlen(c.comment_list[i]));
        break;
    }
    case DEC_MP3:
        if (!drmp3_init(&d->mp3, cb_read, mp3_seek, mp3_tell, NULL, d->f, NULL)) break;
        d->kind = DEC_MP3;
        d->channels = (int)d->mp3.channels;
        d->rate = (int)d->mp3.sampleRate;
        {   /* a seek table: a state loaded or rewound to mid-track seeks without decoding up to it */
            drmp3_uint32 n = 1024;
            d->mp3_seek = malloc(n * sizeof *d->mp3_seek);
            if (d->mp3_seek && drmp3_calculate_seek_points(&d->mp3, &n, d->mp3_seek) && n)
                drmp3_bind_seek_table(&d->mp3, n, d->mp3_seek);
        }
        d->length = drmp3_get_pcm_frame_count(&d->mp3);
        drmp3_seek_to_pcm_frame(&d->mp3, 0);
        break;
    case DEC_FLAC:
        d->flac = drflac_open_with_metadata(flac_read, flac_seek, flac_tell, flac_meta, d, NULL);
        if (!d->flac) break;
        d->kind = DEC_FLAC;
        d->channels = (int)d->flac->channels;
        d->rate = (int)d->flac->sampleRate;
        d->length = d->flac->totalPCMFrameCount;
        break;
    case DEC_WAV:
        if (!drwav_init_with_metadata(&d->wav, cb_read, wav_seek, wav_tell, d->f, 0, NULL)) break;
        d->kind = DEC_WAV;
        d->channels = d->wav.channels;
        d->rate = (int)d->wav.sampleRate;
        d->length = d->wav.totalPCMFrameCount;
        for (drwav_uint32 i = 0; i < d->wav.metadataCount; i++) {
            const drwav_metadata *m = &d->wav.pMetadata[i];
            if (m->type == drwav_metadata_type_smpl && m->data.smpl.sampleLoopCount > 0) {
                d->loop_start = m->data.smpl.pLoops[0].firstSampleOffset;
                d->loop_end = (uint64_t)m->data.smpl.pLoops[0].lastSampleOffset + 1;   /* (its last sample played) */
                break;
            }
        }
        break;
    }
    if (d->kind == DEC_NONE || d->channels < 1 || d->rate < 8000 || d->rate > 384000) {
        if (d->kind == DEC_NONE) {
            fclose(d->f);
            d->f = NULL;
        }
        dec_close(d);
        return false;
    }
    if (d->loop_length && !d->loop_end) d->loop_end = d->loop_start + d->loop_length;
    if (d->loop_end && (d->loop_end <= d->loop_start || (d->length && d->loop_end > d->length))) d->loop_end = 0;
    if (d->length && d->loop_start >= d->length) d->loop_start = 0;
    return true;
}

static bool dec_seek(Decoder *d, uint64_t frame)
{
    bool ok = false;
    switch (d->kind) {
    case DEC_OGG: ok = stb_vorbis_seek(d->ogg, (unsigned)frame) != 0; break;
    case DEC_MP3: ok = drmp3_seek_to_pcm_frame(&d->mp3, frame); break;
    case DEC_FLAC: ok = drflac_seek_to_pcm_frame(d->flac, frame); break;
    case DEC_WAV: ok = drwav_seek_to_pcm_frame(&d->wav, frame); break;
    default: break;
    }
    d->at = frame;
    d->ended = !ok;
    return ok;
}

/* up to n frames as the file has them (channels interleaved) */
static int dec_read_raw(Decoder *d, float *out, int n)
{
    switch (d->kind) {
    case DEC_OGG: return stb_vorbis_get_samples_float_interleaved(d->ogg, d->channels, out, n * d->channels);
    case DEC_MP3: return (int)drmp3_read_pcm_frames_f32(&d->mp3, (drmp3_uint64)n, out);
    case DEC_FLAC: return (int)drflac_read_pcm_frames_f32(d->flac, (drflac_uint64)n, out);
    case DEC_WAV: return (int)drwav_read_pcm_frames_f32(&d->wav, (drwav_uint64)n, out);
    default: return 0;
    }
}

/* n stereo frames of the file as it plays: looping (repeat) from its loop start at its loop
 * end or its end, else silence after its end */
static void dec_read(Decoder *d, float *out, int n, bool repeat)
{
    static float raw[1024 * 8];
    int done = 0, stuck = 0;
    while (done < n) {
        if (d->ended) {
            memset(out + done * 2, 0, (size_t)(n - done) * 2 * sizeof *out);
            return;
        }
        int want = n - done;
        int cap = (int)(sizeof raw / sizeof raw[0]) / (d->channels < 8 ? d->channels : 8);
        if (want > cap) want = cap;
        bool at_loop = repeat && d->loop_end;
        if (at_loop && d->at + (uint64_t)want > d->loop_end) want = (int)(d->loop_end - d->at);
        int got = want > 0 ? dec_read_raw(d, raw, want) : 0;
        int ch = d->channels;
        for (int i = 0; i < got; i++) {
            float l = raw[i * ch], r = ch > 1 ? raw[i * ch + 1] : l;
            out[(done + i) * 2] = l;
            out[(done + i) * 2 + 1] = r;
        }
        done += got;
        d->at += (uint64_t)got;
        if (got == want && !(at_loop && d->at >= d->loop_end)) continue;
        /* the loop's end or the file's */
        if (!repeat || ++stuck > 2) {
            d->ended = true;
            continue;
        }
        if (!dec_seek(d, d->loop_start)) d->ended = true;
        if (got > 0) stuck = 0;
    }
}

/* ---- resampling to 44.1 kHz ------------------------------------------------------------- *
 * Windowed sinc (Kaiser, beta 8), 32 taps, 256 phases interpolated: the cutoff at 95% of the
 * lower of the two rates' halves, so going down (48 kHz) nothing above 21 kHz folds back. */
#define HALF 16
#define TAPS (2 * HALF)
#define PHASES 256
#define PI 3.14159265358979323846
static float fir[PHASES + 1][TAPS];
static int fir_rate;

static double bessel_i0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 30; k++) {
        t *= (x / (2 * k)) * (x / (2 * k));
        s += t;
    }
    return s;
}

static void fir_make(int rate)
{
    double fc = 0.5 * 0.95 * (rate > OUT_RATE ? (double)OUT_RATE / rate : 1.0);   /* cycles per input frame */
    double beta = 8.0, i0b = bessel_i0(beta);
    for (int p = 0; p <= PHASES; p++) {
        double frac = (double)p / PHASES, sum = 0;
        for (int k = 0; k < TAPS; k++) {
            double x = (double)(k - HALF + 1) - frac;   /* taps at frames ip-15 .. ip+16 */
            double s = x == 0 ? 2 * fc : sin(2 * PI * fc * x) / (PI * x);
            double w = x / HALF;
            double win = fabs(w) >= 1 ? 0 : bessel_i0(beta * sqrt(1 - w * w)) / i0b;
            fir[p][k] = (float)(s * win);
            sum += s * win;
        }
        for (int k = 0; k < TAPS; k++) fir[p][k] = (float)(fir[p][k] / sum);
    }
    fir_rate = rate;
}

/* ---- the player ------------------------------------------------------------------------- */

#define BUF 4096   /* stereo frames of the file held for the filter */

static struct {
    bool attached, enabled;
    char dir[1024];
    int count;                       /* tracks with a file at the last look */
    bool has[MAX_TRACK + 1];
    /* the track being played */
    int track;                       /* -1 none */
    bool open;                       /* a file of its own is playing */
    char name[64];
    double open_ms;                  /* how long opening it took (an MP3 is read through once) */
    Decoder dec;
    int64_t next;                    /* the offset the play's next samples should come from */
    /* the file as it plays, resampled: buf holds frames base .. base + n - 1 of its stream */
    float buf[BUF * 2];
    int64_t base;
    int n;
    double t;                        /* the stream frame the next output sample is at */
} M = {.enabled = true, .track = -1};

/* the track's file, if there is one now: path and decoder kind */
static bool find_file(int track, char *path, size_t cap, int *kind, char *name, size_t name_cap)
{
    for (int z = 0; z < 2; z++)
        for (int e = 0; e < N_EXTS; e++) {
            snprintf(name, name_cap, z ? "track%d.%s" : "track%02d.%s", track, EXTS[e]);
            snprintf(path, cap, "%s%s", M.dir, name);
            FILE *f = disc_fopen(path, "rb");
            if (f) {
                fclose(f);
                *kind = DEC_OGG + e;
                return true;
            }
        }
    return false;
}

static void stream_reset(void)
{
    M.n = HALF;   /* (silence before the file's first frame) */
    M.base = -HALF;
    memset(M.buf, 0, sizeof(float) * 2 * HALF);
    M.t = 0;
}

/* Play from `offset` (44.1 kHz samples into the track): the file's frame at the same time,
 * within its loop if the play repeats and it is shorter. */
static void play_from(int64_t offset, bool repeat)
{
    Decoder *d = &M.dec;
    uint64_t f = (uint64_t)((double)offset * d->rate / OUT_RATE + 0.5);
    uint64_t end = d->loop_end ? d->loop_end : d->length;
    if (d->length && f >= (d->loop_end ? d->loop_end : d->length)) {
        if (repeat && end > d->loop_start) f = d->loop_start + (f - end) % (end - d->loop_start);
        else f = d->length;
    }
    if (d->length && f >= d->length) {
        d->ended = true;
        d->at = f;
    } else {
        dec_seek(d, f);
    }
    stream_reset();
}

static void track_close(void)
{
    if (M.open) dec_close(&M.dec);
    M.open = false;
}

/* the track's file, opened from its start (false: none, or it will not open) */
static bool track_open(int track)
{
    track_close();
    char path[1200];
    int kind;
    if (track < 1 || track > MAX_TRACK || !find_file(track, path, sizeof path, &kind, M.name, sizeof M.name)) return false;
    struct timespec t0, t1;
    timespec_get(&t0, TIME_UTC);
    bool ok = dec_open(&M.dec, path, kind);
    timespec_get(&t1, TIME_UTC);
    M.open_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (!ok) {
        fprintf(stderr, "[music] track %d: %s could not be read: the disc's track plays\n", track, M.name);
        return false;
    }
    if (M.dec.rate != OUT_RATE && fir_rate != M.dec.rate) fir_make(M.dec.rate);
    M.open = true;
    return true;
}

static bool source(void *ctx, int track, int64_t start, int64_t end, bool repeat, int64_t offset, int16_t *out,
                   int frames)
{
    (void)ctx;
    if (!M.enabled) {
        M.track = -1;
        return false;
    }
    bool same = track == M.track;
    bool goes_on = same && offset == M.next;                           /* the play going on */
    bool loops = same && repeat && offset == start && M.next == end;   /* the game repeating it */
    if (!goes_on && !loops) {
        /* a new play (CD_PLAY), or a jump (a state loaded, rewind): the file is looked for
         * again, so one put in the folder meanwhile is used from the track's next start */
        if (!same || offset == start) {
            bool was = M.open;
            if (track_open(track)) {
                if (!same || !was)
                    fprintf(stderr, "[music] track %d: %s (%d Hz, %d channel%s%s; opened in %.1f ms)\n", track, M.name,
                            M.dec.rate, M.dec.channels, M.dec.channels == 1 ? "" : "s",
                            M.dec.loop_end || M.dec.loop_start ? ", loop points" : "", M.open_ms);
            } else if (!same) {
                fprintf(stderr, "[music] track %d: from the disc (music/track%02d.ogg, .mp3, .flac or .wav replaces it)\n", track,
                        track);
            }
        }
        M.track = track;
        if (M.open) play_from(offset - start, repeat);   /* (the time into the play) */
    }
    M.next = offset + frames;
    if (M.next >= end && !repeat) M.next = end;
    if (!M.open) return false;

    Decoder *d = &M.dec;
    if (d->rate == OUT_RATE) {   /* (the same rate: as the file has it) */
        static float tmp[1024 * 2];
        for (int done = 0; done < frames;) {
            int k = frames - done > 1024 ? 1024 : frames - done;
            dec_read(d, tmp, k, repeat);
            for (int i = 0; i < k * 2; i++) {
                float v = tmp[i] * 32767.0f;
                out[done * 2 + i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)lrintf(v));
            }
            done += k;
        }
        return true;
    }
    double step = (double)d->rate / OUT_RATE;
    for (int i = 0; i < frames; i++) {
        int64_t ip = (int64_t)floor(M.t);
        /* the frames ip-15 .. ip+16 in the buffer: older ones dropped (once half the buffer
         * is behind), newer ones read */
        int64_t keep = ip - HALF + 1;
        if (keep - M.base > BUF / 2) {
            int drop = (int)(keep - M.base);
            if (drop > M.n) drop = M.n;
            memmove(M.buf, M.buf + drop * 2, (size_t)(M.n - drop) * 2 * sizeof(float));
            M.n -= drop;
            M.base += drop;
        }
        int64_t need = ip + HALF + 1 - M.base;   /* frames the buffer must hold */
        if (need > M.n) {
            int more = BUF - M.n;   /* (read ahead as far as the buffer allows) */
            if (more < need - M.n) more = (int)(need - M.n);
            dec_read(d, M.buf + M.n * 2, more, repeat);
            M.n += more;
        }
        double fr = (M.t - (double)ip) * PHASES;
        int p = (int)fr;
        float a = (float)(fr - p);
        const float *h0 = fir[p], *h1 = fir[p + 1];
        const float *x = M.buf + (ip - HALF + 1 - M.base) * 2;
        float l = 0, r = 0;
        for (int k = 0; k < TAPS; k++) {
            float h = h0[k] + (h1[k] - h0[k]) * a;
            l += h * x[k * 2];
            r += h * x[k * 2 + 1];
        }
        l *= 32767.0f;
        r *= 32767.0f;
        out[i * 2] = (int16_t)(l > 32767.0f ? 32767 : l < -32768.0f ? -32768 : (int)lrintf(l));
        out[i * 2 + 1] = (int16_t)(r > 32767.0f ? 32767 : r < -32768.0f ? -32768 : (int)lrintf(r));
        M.t += step;
    }
    return true;
}

int music_init(const char *dir)
{
    snprintf(M.dir, sizeof M.dir, "%s", dir ? dir : "");
    track_close();
    M.track = -1;
    M.count = 0;
    char list[512] = "", path[1200], name[64];
    size_t used = 0;
    for (int t = 1; t <= MAX_TRACK; t++) {
        int kind;
        M.has[t] = find_file(t, path, sizeof path, &kind, name, sizeof name);
        if (!M.has[t]) continue;
        M.count++;
        int w = snprintf(list + used, sizeof list - used, "%s%s", used ? ", " : "", name);
        if (w > 0 && used + (size_t)w < sizeof list) used += (size_t)w;
    }
    if (M.count)
        fprintf(stderr, "[music] custom music: %d track%s in %s (%s)%s\n", M.count, M.count == 1 ? "" : "s", M.dir, list,
                M.enabled ? "" : "; off in Gameplay > Custom music");
    else
        fprintf(stderr, "[music] custom music: none (music/trackNN.ogg, .mp3, .flac or .wav in the profile folder)\n");
    if (!M.attached) {
        pce_set_cdda_source(source, NULL);
        M.attached = true;
    }
    return M.count;
}

void music_enable(bool on)
{
    if (on != M.enabled) fprintf(stderr, "[music] custom music %s\n", on ? "on" : "off");
    M.enabled = on;
    if (!on) track_close();
}

int music_count(void) { return M.count; }
