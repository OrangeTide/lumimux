/* gut_vt_parse.h : a reusable VT500 escape sequence tokenizer.
 *
 * This is the state machine that turns a byte stream into terminal
 * tokens. It recognises the structure of C0 and C1 controls, ESC, CSI,
 * DCS, OSC and the string families, and reports each complete token
 * through a vtable. It holds no screen and interprets nothing, so an
 * emulator supplies the meaning: guterm's gut_vt is one such emulator,
 * and the lumi and birdie terminals are others. Keeping the tokenizer in
 * one place lets all three share exactly the same parsing.
 *
 * It depends only on the C standard library. Define
 * GUT_VT_PARSE_IMPLEMENTATION in exactly one translation unit before
 * including it to get the implementation.
 */

#ifndef GUT_VT_PARSE_H
#define GUT_VT_PARSE_H

#include <stddef.h>
#include <stdint.h>

#ifndef GUT_VT_PARSE_MAX_PARAMS
#define GUT_VT_PARSE_MAX_PARAMS 16
#endif

#ifndef GUT_VT_PARSE_OSC_MAX
#define GUT_VT_PARSE_OSC_MAX (1 << 20)   /* longest OSC string kept */
#endif

/* The codepoint reported for malformed UTF-8 input, U+FFFD. */
#define GUT_VT_PARSE_RUNE_ERROR 0xFFFDu

/* The numeric parameters of a CSI control and the bytes that qualify its
 * final byte. A parameter left empty, as the 1 in "CSI ;1 H", is -1.
 *   priv     the private marker byte, one of < = > ? (0x3C-0x3F), or 0.
 *   intermed the last intermediate byte (0x20-0x2F), such as the space of
 *            DECSCUSR or the ! of DECSTR, or 0.
 *   sub      bit i is set when params[i] followed a ':' rather than a
 *            ';', marking it a subparameter of its group, as the ITU
 *            color forms of SGR 38, 48 and 58 and the style of SGR 4 use.
 */
struct gut_vt_params {
    int params[GUT_VT_PARSE_MAX_PARAMS];
    int nparam;
    int priv;
    int intermed;
    unsigned sub;
};

/* The actions the tokenizer reports. ctx is passed straight back to each.
 * Any callback may be NULL and is then skipped.
 *   print     one display codepoint; the client decides its width and
 *             maps it through the active character set.
 *   execute   a C0 control byte, 0x00 to 0x1F.
 *   csi       a complete CSI sequence, with its parameters and markers.
 *   esc       a complete ESC sequence; intermed is its intermediate or 0.
 *   osc       a complete OSC string, the bytes between ESC ] and the
 *             terminator, with a NUL written at data[len].
 *   dcs_start a DCS, SOS, PM or APC string begins; introducer is 'P',
 *             'X', '^' or '_'. The parameters and final byte of a DCS are
 *             part of the body, delivered through dcs_put, so a client
 *             that passes the string on keeps it byte for byte.
 *   dcs_put   one raw byte of the string body.
 *   dcs_end   the string ends; aborted is nonzero when CAN or SUB cut it
 *             short rather than a proper terminator.
 * The dcs_* trio lets a client stream a long string, a sixel picture for
 * one, without the tokenizer holding it all in memory. */
struct gut_vt_sink {
    void (*print)(void *ctx, uint32_t cp);
    void (*execute)(void *ctx, unsigned char c);
    void (*csi)(void *ctx, const struct gut_vt_params *p, int final);
    void (*esc)(void *ctx, int intermed, int final);
    void (*osc)(void *ctx, const char *data, size_t len);
    void (*dcs_start)(void *ctx, int introducer);
    void (*dcs_put)(void *ctx, unsigned char c);
    void (*dcs_end)(void *ctx, int aborted);
};

/* The tokenizer's own state. Zero it before first use, or hand it to
 * gut_vt_parse_reset. gut_vt_parse_free releases the OSC buffer it may
 * have grown. The sink and ctx are kept here so feeding is one call. */
struct gut_vt_parse {
    int state;
    struct gut_vt_params p;
    int cur_param;
    int has_digit;

    unsigned char utf8_buf[4];
    int utf8_len, utf8_need;

    char *osc;                  /* grows up to GUT_VT_PARSE_OSC_MAX */
    size_t osc_len, osc_cap;
    int osc_overflow;           /* string too long: dropped at the end */

    const struct gut_vt_sink *sink;
    void *ctx;
};

/* Point the tokenizer at a sink and reset it. */
void gut_vt_parse_init(struct gut_vt_parse *t, const struct gut_vt_sink *sink,
                       void *ctx);
/* Return to the ground state, discarding a half-read sequence. The sink
 * stays attached. */
void gut_vt_parse_reset(struct gut_vt_parse *t);
/* Release the OSC buffer. The tokenizer is reusable after an init. */
void gut_vt_parse_free(struct gut_vt_parse *t);
/* Feed a chunk of bytes, reporting tokens through the sink as they
 * complete. */
void gut_vt_parse_feed(struct gut_vt_parse *t, const char *data, size_t len);

#endif /* GUT_VT_PARSE_H */

/* ------------------------------------------------------------------ */

#ifdef GUT_VT_PARSE_IMPLEMENTATION
#ifndef GUT_VT_PARSE_IMPLEMENTATION_DONE
#define GUT_VT_PARSE_IMPLEMENTATION_DONE

#include <stdlib.h>
#include <string.h>

enum {
    GUT_VT_PS_GROUND,
    GUT_VT_PS_ESCAPE,
    GUT_VT_PS_ESCAPE_INTERMED,
    GUT_VT_PS_CSI_ENTRY,
    GUT_VT_PS_CSI_PARAM,
    GUT_VT_PS_CSI_INTERMED,
    GUT_VT_PS_CSI_IGNORE,
    GUT_VT_PS_DCS_STRING,
    GUT_VT_PS_OSC_STRING
};

void
gut_vt_parse_reset(struct gut_vt_parse *t)
{
    t->state = GUT_VT_PS_GROUND;
    memset(&t->p, 0, sizeof(t->p));
    t->cur_param = 0;
    t->has_digit = 0;
    t->utf8_len = 0;
    t->utf8_need = 0;
    t->osc_len = 0;
    t->osc_overflow = 0;
}

void
gut_vt_parse_init(struct gut_vt_parse *t, const struct gut_vt_sink *sink,
                  void *ctx)
{
    t->osc = NULL;
    t->osc_cap = 0;
    t->sink = sink;
    t->ctx = ctx;
    gut_vt_parse_reset(t);
}

void
gut_vt_parse_free(struct gut_vt_parse *t)
{
    free(t->osc);
    t->osc = NULL;
    t->osc_cap = 0;
    t->osc_len = 0;
}

/* Decode a whole UTF-8 sequence already gathered in buf. */
static uint32_t
gut_vt_parse_utf8(const unsigned char *buf, int len)
{
    uint32_t cp;

    if (len == 2)
        cp = (uint32_t)(buf[0] & 0x1F) << 6 | (buf[1] & 0x3F);
    else if (len == 3)
        cp = (uint32_t)(buf[0] & 0x0F) << 12 | (uint32_t)(buf[1] & 0x3F) << 6 |
             (buf[2] & 0x3F);
    else if (len == 4)
        cp = (uint32_t)(buf[0] & 0x07) << 18 | (uint32_t)(buf[1] & 0x3F) << 12 |
             (uint32_t)(buf[2] & 0x3F) << 6 | (buf[3] & 0x3F);
    else
        return GUT_VT_PARSE_RUNE_ERROR;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return GUT_VT_PARSE_RUNE_ERROR;
    return cp;
}

static void
gut_vt_parse_print(struct gut_vt_parse *t, uint32_t cp)
{
    if (t->sink->print)
        t->sink->print(t->ctx, cp);
}

static void
gut_vt_parse_execute(struct gut_vt_parse *t, unsigned char c)
{
    if (t->sink->execute)
        t->sink->execute(t->ctx, c);
}

/* Ground state: UTF-8 assembly, control bytes and plain ASCII. */
static void
gut_vt_parse_ground(struct gut_vt_parse *t, unsigned char c)
{
    if (t->utf8_need > 0) {
        if ((c & 0xC0) == 0x80) {
            t->utf8_buf[t->utf8_len++] = c;
            if (t->utf8_len >= t->utf8_need) {
                gut_vt_parse_print(t,
                    gut_vt_parse_utf8(t->utf8_buf, t->utf8_len));
                t->utf8_need = 0;
                t->utf8_len = 0;
            }
            return;
        }
        gut_vt_parse_print(t, GUT_VT_PARSE_RUNE_ERROR);
        t->utf8_need = 0;
        t->utf8_len = 0;
    }
    if (c < 0x20) {
        gut_vt_parse_execute(t, c);
        return;
    }
    if (c == 0x7F)
        return;
    if (c < 0x80) {
        gut_vt_parse_print(t, c);
        return;
    }
    t->utf8_buf[0] = c;
    t->utf8_len = 1;
    if ((c & 0xE0) == 0xC0)
        t->utf8_need = 2;
    else if ((c & 0xF0) == 0xE0)
        t->utf8_need = 3;
    else if ((c & 0xF8) == 0xF0)
        t->utf8_need = 4;
    else {
        gut_vt_parse_print(t, GUT_VT_PARSE_RUNE_ERROR);
        t->utf8_need = 0;
        t->utf8_len = 0;
    }
}

static void
gut_vt_parse_seq_reset(struct gut_vt_parse *t)
{
    t->p.nparam = 0;
    t->p.priv = 0;
    t->p.intermed = 0;
    t->p.sub = 0;
    t->cur_param = 0;
    t->has_digit = 0;
}

static void
gut_vt_parse_finish_param(struct gut_vt_parse *t)
{
    if (t->p.nparam < GUT_VT_PARSE_MAX_PARAMS)
        t->p.params[t->p.nparam++] = t->has_digit ? t->cur_param : -1;
    t->cur_param = 0;
    t->has_digit = 0;
}

/* Append a byte to the OSC string, growing the buffer up to the cap. */
static void
gut_vt_parse_osc_put(struct gut_vt_parse *t, char c)
{
    if (t->osc_overflow)
        return;
    if (t->osc_len + 1 >= t->osc_cap) {
        size_t cap = t->osc_cap ? t->osc_cap * 2 : 256;
        char *grown;

        if (t->osc_len + 1 >= (size_t)GUT_VT_PARSE_OSC_MAX) {
            t->osc_overflow = 1;
            return;
        }
        grown = (char *)realloc(t->osc, cap);
        if (!grown) {
            t->osc_overflow = 1;
            return;
        }
        t->osc = grown;
        t->osc_cap = cap;
    }
    t->osc[t->osc_len++] = c;
}

static void
gut_vt_parse_osc_end(struct gut_vt_parse *t)
{
    if (!t->osc_overflow && t->sink->osc) {
        t->osc[t->osc_len] = '\0';    /* the buffer keeps a spare byte */
        t->sink->osc(t->ctx, t->osc, t->osc_len);
    }
    t->osc_len = 0;
    t->osc_overflow = 0;
}

static void
gut_vt_parse_csi(struct gut_vt_parse *t, int final)
{
    if (t->sink->csi)
        t->sink->csi(t->ctx, &t->p, final);
}

static void
gut_vt_parse_esc(struct gut_vt_parse *t, int final)
{
    if (t->sink->esc)
        t->sink->esc(t->ctx, t->p.intermed, final);
}

static void
gut_vt_parse_dcs_end(struct gut_vt_parse *t, int aborted)
{
    if (t->sink->dcs_end)
        t->sink->dcs_end(t->ctx, aborted);
}

static void
gut_vt_parse_byte(struct gut_vt_parse *t, unsigned char c)
{
    if (c == 0x1B) {
        if (t->state == GUT_VT_PS_OSC_STRING)
            gut_vt_parse_osc_end(t);
        else if (t->state == GUT_VT_PS_DCS_STRING)
            gut_vt_parse_dcs_end(t, 0);
        t->utf8_need = 0;
        t->utf8_len = 0;
        t->state = GUT_VT_PS_ESCAPE;
        gut_vt_parse_seq_reset(t);
        return;
    }
    if (c == 0x18 || c == 0x1A) {
        /* CAN and SUB abandon any string or sequence in progress */
        if (t->state == GUT_VT_PS_DCS_STRING)
            gut_vt_parse_dcs_end(t, 1);
        else if (t->state == GUT_VT_PS_OSC_STRING) {
            t->osc_len = 0;
            t->osc_overflow = 0;
        }
        t->state = GUT_VT_PS_GROUND;
        return;
    }
    if (t->state != GUT_VT_PS_GROUND && t->state != GUT_VT_PS_OSC_STRING &&
        t->state != GUT_VT_PS_DCS_STRING) {
        if (c == 0x07 || (c >= 0x08 && c <= 0x0D)) {
            gut_vt_parse_execute(t, c);
            return;
        }
    }

    switch (t->state) {
    case GUT_VT_PS_GROUND:
        gut_vt_parse_ground(t, c);
        break;
    case GUT_VT_PS_ESCAPE:
        if (c == '[') {
            gut_vt_parse_seq_reset(t);
            t->state = GUT_VT_PS_CSI_ENTRY;
        } else if (c == ']') {
            t->osc_len = 0;
            t->osc_overflow = 0;
            t->state = GUT_VT_PS_OSC_STRING;
        } else if (c == 'P' || c == 'X' || c == '^' || c == '_') {
            if (t->sink->dcs_start)
                t->sink->dcs_start(t->ctx, c);
            t->state = GUT_VT_PS_DCS_STRING;
        } else if (c >= 0x20 && c <= 0x2F) {
            t->p.intermed = c;
            t->state = GUT_VT_PS_ESCAPE_INTERMED;
        } else if (c >= 0x30 && c <= 0x7E) {
            t->state = GUT_VT_PS_GROUND;
            gut_vt_parse_esc(t, c);
        } else {
            t->state = GUT_VT_PS_GROUND;
        }
        break;
    case GUT_VT_PS_ESCAPE_INTERMED:
        if (c >= 0x20 && c <= 0x2F) {
            t->p.intermed = c;
        } else if (c >= 0x30 && c <= 0x7E) {
            t->state = GUT_VT_PS_GROUND;
            gut_vt_parse_esc(t, c);
        } else {
            t->state = GUT_VT_PS_GROUND;
        }
        break;
    case GUT_VT_PS_CSI_ENTRY:
        if (c >= '0' && c <= '9') {
            t->cur_param = c - '0';
            t->has_digit = 1;
            t->state = GUT_VT_PS_CSI_PARAM;
        } else if (c == ';') {
            gut_vt_parse_finish_param(t);
            t->state = GUT_VT_PS_CSI_PARAM;
        } else if (c >= 0x3C && c <= 0x3F) {
            t->p.priv = c;
            t->state = GUT_VT_PS_CSI_PARAM;
        } else if (c >= 0x20 && c <= 0x2F) {
            t->p.intermed = c;
            t->state = GUT_VT_PS_CSI_INTERMED;
        } else if (c >= 0x40 && c <= 0x7E) {
            gut_vt_parse_finish_param(t);
            t->state = GUT_VT_PS_GROUND;
            gut_vt_parse_csi(t, c);
        } else {
            t->state = GUT_VT_PS_GROUND;
        }
        break;
    case GUT_VT_PS_CSI_PARAM:
        if (c >= '0' && c <= '9') {
            if (t->cur_param < 65535)
                t->cur_param = t->cur_param * 10 + (c - '0');
            t->has_digit = 1;
        } else if (c == ';' || c == ':') {
            gut_vt_parse_finish_param(t);
            /* a ':' marks the param that follows as a subparameter */
            if (c == ':' && t->p.nparam < GUT_VT_PARSE_MAX_PARAMS)
                t->p.sub |= 1u << (unsigned)t->p.nparam;
        } else if (c >= 0x20 && c <= 0x2F) {
            gut_vt_parse_finish_param(t);
            t->p.intermed = c;
            t->state = GUT_VT_PS_CSI_INTERMED;
        } else if (c >= 0x40 && c <= 0x7E) {
            gut_vt_parse_finish_param(t);
            t->state = GUT_VT_PS_GROUND;
            gut_vt_parse_csi(t, c);
        } else if (c >= 0x3C && c <= 0x3F) {
            t->state = GUT_VT_PS_CSI_IGNORE;
        } else {
            t->state = GUT_VT_PS_GROUND;
        }
        break;
    case GUT_VT_PS_CSI_INTERMED:
        if (c >= 0x20 && c <= 0x2F) {
            /* further intermediates: keep the first */
        } else if (c >= 0x40 && c <= 0x7E) {
            t->state = GUT_VT_PS_GROUND;
            gut_vt_parse_csi(t, c);
        } else {
            t->state = GUT_VT_PS_CSI_IGNORE;
        }
        break;
    case GUT_VT_PS_CSI_IGNORE:
        if (c >= 0x40 && c <= 0x7E)
            t->state = GUT_VT_PS_GROUND;
        break;
    case GUT_VT_PS_DCS_STRING:
        if (t->sink->dcs_put)
            t->sink->dcs_put(t->ctx, c);
        break;
    case GUT_VT_PS_OSC_STRING:
        if (c == 0x07) {
            gut_vt_parse_osc_end(t);
            t->state = GUT_VT_PS_GROUND;
        } else {
            gut_vt_parse_osc_put(t, (char)c);
        }
        break;
    }
}

void
gut_vt_parse_feed(struct gut_vt_parse *t, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++)
        gut_vt_parse_byte(t, (unsigned char)data[i]);
}

#endif /* GUT_VT_PARSE_IMPLEMENTATION_DONE */
#endif /* GUT_VT_PARSE_IMPLEMENTATION */
