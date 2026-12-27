/* vt_parse.c : VT escape sequence state machine parser */

/* The state machine itself lives in gut_vt_parse.h, the tokenizer shared
 * with the guterm and birdie terminals, so the three parse identically.
 * This file is a thin shim: it drives that tokenizer and translates its
 * tokens into the struct vt_ops vtable callbacks, computing glyph widths
 * and buffering DCS strings the way the rest of lumi expects. */

#include "vt_parse.h"
#include "utf8.h"
#include "rune_width.h"
#include "xmalloc.h"

/* keep lumi's historical OSC cap; the tokenizer drops a longer one whole */
#define GUT_VT_PARSE_OSC_MAX	(256 * 1024)
#define GUT_VT_PARSE_IMPLEMENTATION
#include "gut_vt_parse.h"

#include <stdlib.h>
#include <string.h>

#define VT_DCS_MAX	(16 * 1024 * 1024)	/* 16 MB cap */
#define VT_DCS_INIT	4096

struct vt_parse {
	struct gut_vt_parse tok;
	const struct vt_ops *ops;
	void		*ctx;

	vt_parse_osc_cb	osc_cb;
	void		*osc_ctx;

	/* DCS passthrough: the tokenizer streams the body raw, so the shim
	 * gathers it to hand over whole, the way the old parser did. */
	char		*dcs_buf;
	size_t		dcs_len;
	size_t		dcs_cap;
	int		dcs_introducer;
	vt_parse_dcs_cb	dcs_cb;
	void		*dcs_ctx;
};

/* ---- tokenizer sink: turn tokens into vt_ops calls ---- */

static void
sink_print(void *ctx, uint32_t cp)
{
	struct vt_parse *p = ctx;
	int w;

	if (!p->ops->print)
		return;
	w = rune_width(cp);
	if (w < 0)
		w = 1;
	p->ops->print(p->ctx, cp, w);
}

static void
sink_execute(void *ctx, unsigned char c)
{
	struct vt_parse *p = ctx;

	if (p->ops->execute)
		p->ops->execute(p->ctx, c);
}

static void
sink_csi(void *ctx, const struct gut_vt_params *gp, int final)
{
	struct vt_parse *p = ctx;

	if (p->ops->csi)
		/* the old parser kept one intermediate slot that the private
		 * marker and a later intermediate shared, last one winning;
		 * reproduce that so the ops layer sees what it always has */
		p->ops->csi(p->ctx, gp->params, gp->nparam,
		    gp->intermed ? gp->intermed : gp->priv, final);
}

static void
sink_esc(void *ctx, int intermed, int final)
{
	struct vt_parse *p = ctx;

	if (p->ops->esc)
		p->ops->esc(p->ctx, intermed, final);
}

static void
sink_osc(void *ctx, const char *data, size_t len)
{
	struct vt_parse *p = ctx;

	/* trim a truncated UTF-8 sequence off the end, as titles may carry */
	len = utf8_trunc(data, len + 1);
	if (p->ops->osc)
		p->ops->osc(p->ctx, data, len);
	if (p->osc_cb)
		p->osc_cb(p->osc_ctx, data, len);
}

static void
sink_dcs_start(void *ctx, int introducer)
{
	struct vt_parse *p = ctx;

	p->dcs_introducer = introducer;
	p->dcs_len = 0;
}

static void
sink_dcs_put(void *ctx, unsigned char c)
{
	struct vt_parse *p = ctx;

	if (p->dcs_len >= VT_DCS_MAX)
		return;
	if (p->dcs_len >= p->dcs_cap) {
		size_t newcap = p->dcs_cap ? p->dcs_cap * 2 : VT_DCS_INIT;
		char *newbuf;

		if (newcap > VT_DCS_MAX)
			newcap = VT_DCS_MAX;
		newbuf = realloc(p->dcs_buf, newcap);
		if (!newbuf)
			return;
		p->dcs_buf = newbuf;
		p->dcs_cap = newcap;
	}
	p->dcs_buf[p->dcs_len++] = (char)c;
}

static void
sink_dcs_end(void *ctx, int aborted)
{
	struct vt_parse *p = ctx;

	if (!aborted && p->dcs_cb && p->dcs_len > 0)
		p->dcs_cb(p->dcs_ctx, p->dcs_introducer, p->dcs_buf, p->dcs_len);
	p->dcs_len = 0;
}

static const struct gut_vt_sink vt_sink = {
	sink_print,
	sink_execute,
	sink_csi,
	sink_esc,
	sink_osc,
	sink_dcs_start,
	sink_dcs_put,
	sink_dcs_end,
};

/* ---- public API ---- */

struct vt_parse *
vt_parse_new(const struct vt_ops *ops, void *ctx)
{
	struct vt_parse *p;

	p = xcalloc(1, sizeof(*p));
	p->ops = ops;
	p->ctx = ctx;
	gut_vt_parse_init(&p->tok, &vt_sink, p);
	return p;
}

void
vt_parse_free(struct vt_parse *p)
{
	gut_vt_parse_free(&p->tok);
	free(p->dcs_buf);
	free(p);
}

void
vt_parse_set_dcs_cb(struct vt_parse *p, vt_parse_dcs_cb cb, void *ctx)
{
	p->dcs_cb = cb;
	p->dcs_ctx = ctx;
}

void
vt_parse_set_osc_cb(struct vt_parse *p, vt_parse_osc_cb cb, void *ctx)
{
	p->osc_cb = cb;
	p->osc_ctx = ctx;
}

void
vt_parse_reset(struct vt_parse *p)
{
	gut_vt_parse_reset(&p->tok);
	p->dcs_len = 0;
}

void
vt_parse_feed(struct vt_parse *p, const char *data, size_t len)
{
	gut_vt_parse_feed(&p->tok, data, len);
}
