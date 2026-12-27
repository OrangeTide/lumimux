/* test_vt.c : tests for libvt */
/* Copyright (c) 2026 Jon Mayo
 * Licensed under MIT-0 OR PUBLIC DOMAIN */

#include "vt_parse.h"
#include "vt_buf.h"
#include "vt_cell.h"
#include "vt_state.h"
#include "vt_ops.h"
#include "rune_width.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

static int test_count;
static int fail_count;

#define TEST(name) \
	do { \
		test_count++; \
		printf("  %s ... ", name); \
	} while (0)

#define PASS() \
	do { \
		printf("ok\n"); \
	} while (0)

#define FAIL(msg) \
	do { \
		printf("FAIL: %s\n", msg); \
		fail_count++; \
	} while (0)

#define ASSERT(cond, msg) \
	do { \
		if (!(cond)) { \
			FAIL(msg); \
			return; \
		} \
	} while (0)

/* ---- buffer tests ---- */

static void
test_buf_new_free(void)
{
	struct vt_buf *buf;

	TEST("buf new/free");
	buf = vt_buf_new(24, 80, 100);
	ASSERT(buf != NULL, "vt_buf_new returned NULL");
	ASSERT(vt_buf_rows(buf) == 24, "wrong rows");
	ASSERT(vt_buf_cols(buf) == 80, "wrong cols");
	vt_buf_free(buf);
	PASS();
}

static void
test_buf_cell_access(void)
{
	struct vt_buf *buf;
	struct vt_cell *c;

	TEST("buf cell access");
	buf = vt_buf_new(24, 80, 0);
	ASSERT(buf != NULL, "buf new failed");

	c = vt_buf_cell(buf, 0, 0);
	ASSERT(c != NULL, "cell(0,0) is NULL");
	ASSERT(c->codepoint == ' ', "initial cell not space");

	/* write and read back */
	c->codepoint = 'A';
	c = vt_buf_cell(buf, 0, 0);
	ASSERT(c->codepoint == 'A', "cell read-back failed");

	/* out of bounds */
	ASSERT(vt_buf_cell(buf, -1, 0) == NULL, "negative row not NULL");
	ASSERT(vt_buf_cell(buf, 24, 0) == NULL, "row past end not NULL");
	ASSERT(vt_buf_cell(buf, 0, 80) == NULL, "col past end not NULL");

	vt_buf_free(buf);
	PASS();
}

static void
test_buf_scroll_up(void)
{
	struct vt_buf *buf;
	struct vt_cell *c;

	TEST("buf scroll up");
	buf = vt_buf_new(3, 10, 100);
	ASSERT(buf != NULL, "buf new failed");

	/* put markers in each row */
	vt_buf_cell(buf, 0, 0)->codepoint = '0';
	vt_buf_cell(buf, 1, 0)->codepoint = '1';
	vt_buf_cell(buf, 2, 0)->codepoint = '2';

	/* a no-op scroll must not bump the generation counter */
	{
		unsigned gen0 = vt_buf_scroll_gen(buf);

		vt_buf_scroll(buf, 0, 3, 0,
		    (struct vt_color){ .type = VT_COLOR_DEFAULT });
		ASSERT(vt_buf_scroll_gen(buf) == gen0,
		    "no-op scroll bumped gen");

		/* scroll up 1 line -- row 0 goes to scrollback */
		vt_buf_scroll(buf, 0, 3, 1,
		    (struct vt_color){ .type = VT_COLOR_DEFAULT });
		ASSERT(vt_buf_scroll_gen(buf) != gen0,
		    "real scroll did not bump gen");
	}

	c = vt_buf_cell(buf, 0, 0);
	ASSERT(c->codepoint == '1', "row 0 should be old row 1");
	c = vt_buf_cell(buf, 1, 0);
	ASSERT(c->codepoint == '2', "row 1 should be old row 2");
	c = vt_buf_cell(buf, 2, 0);
	ASSERT(c->codepoint == ' ', "row 2 should be blank");

	/* check scrollback */
	ASSERT(vt_buf_scrollback_lines(buf) == 1, "should have 1 scrollback");
	{
		struct vt_row *sr = vt_buf_scrollback_row(buf, -1);

		ASSERT(sr != NULL, "scrollback row is NULL");
		ASSERT(sr->cells[0].codepoint == '0',
		    "scrollback content wrong");
	}

	vt_buf_free(buf);
	PASS();
}

static void
test_buf_scroll_down(void)
{
	struct vt_buf *buf;
	struct vt_cell *c;

	TEST("buf scroll down");
	buf = vt_buf_new(3, 10, 0);
	ASSERT(buf != NULL, "buf new failed");

	vt_buf_cell(buf, 0, 0)->codepoint = 'A';
	vt_buf_cell(buf, 1, 0)->codepoint = 'B';
	vt_buf_cell(buf, 2, 0)->codepoint = 'C';

	/* scroll down 1 */
	vt_buf_scroll(buf, 0, 3, -1,
	    (struct vt_color){ .type = VT_COLOR_DEFAULT });

	c = vt_buf_cell(buf, 0, 0);
	ASSERT(c->codepoint == ' ', "row 0 should be blank");
	c = vt_buf_cell(buf, 1, 0);
	ASSERT(c->codepoint == 'A', "row 1 should be old row 0");
	c = vt_buf_cell(buf, 2, 0);
	ASSERT(c->codepoint == 'B', "row 2 should be old row 1");

	vt_buf_free(buf);
	PASS();
}

static void
test_buf_resize(void)
{
	struct vt_buf *buf;
	struct vt_cell *c;

	TEST("buf resize preserves content");
	buf = vt_buf_new(24, 80, 0);
	ASSERT(buf != NULL, "buf new failed");

	vt_buf_cell(buf, 0, 0)->codepoint = 'X';

	ASSERT(vt_buf_resize(buf, 30, 120) == 0, "resize failed");
	ASSERT(vt_buf_rows(buf) == 30, "wrong rows after resize");
	ASSERT(vt_buf_cols(buf) == 120, "wrong cols after resize");

	c = vt_buf_cell(buf, 0, 0);
	ASSERT(c->codepoint == 'X', "content lost after resize");

	vt_buf_free(buf);
	PASS();
}

/* ---- state tests ---- */

static void
test_state_new_free(void)
{
	struct vt_state *st;

	TEST("state new/free");
	st = vt_state_new(24, 80, 2000);
	ASSERT(st != NULL, "vt_state_new returned NULL");
	ASSERT(st->cursor_row == 0, "cursor_row not 0");
	ASSERT(st->cursor_col == 0, "cursor_col not 0");
	ASSERT(st->modes & VT_MODE_AUTOWRAP, "autowrap not set");
	vt_state_free(st);
	PASS();
}

static void
test_state_putchar(void)
{
	struct vt_state *st;
	struct vt_cell *c;

	TEST("state putchar");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");

	vt_state_putchar(st, 'H', 1);
	vt_state_putchar(st, 'i', 1);

	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == 'H', "cell 0 wrong");
	c = vt_buf_cell(st->buf, 0, 1);
	ASSERT(c->codepoint == 'i', "cell 1 wrong");
	ASSERT(st->cursor_col == 2, "cursor_col wrong");

	vt_state_free(st);
	PASS();
}

static void
test_state_autowrap(void)
{
	struct vt_state *st;
	struct vt_cell *c;
	int i;

	TEST("state autowrap");
	st = vt_state_new(3, 5, 0);
	ASSERT(st != NULL, "state new failed");

	/* fill first row */
	for (i = 0; i < 5; i++)
		vt_state_putchar(st, 'A' + i, 1);

	/* next char should wrap */
	vt_state_putchar(st, 'F', 1);

	ASSERT(st->cursor_row == 1, "should be on row 1");
	ASSERT(st->cursor_col == 1, "should be at col 1");
	c = vt_buf_cell(st->buf, 1, 0);
	ASSERT(c->codepoint == 'F', "wrapped char wrong");

	vt_state_free(st);
	PASS();
}

static void
test_state_altscreen(void)
{
	struct vt_state *st;
	struct vt_cell *c;

	TEST("state altscreen enter/leave");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");

	/* write on primary */
	vt_state_putchar(st, 'P', 1);

	vt_state_altscreen_enter(st);
	ASSERT(st->modes & VT_MODE_ALTSCREEN, "altscreen mode not set");

	/* alt screen should be blank */
	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == ' ', "alt screen not blank");

	/* write on alt */
	vt_state_putchar(st, 'A', 1);

	vt_state_altscreen_leave(st);
	ASSERT(!(st->modes & VT_MODE_ALTSCREEN), "altscreen mode still set");

	/* primary should still have 'P' */
	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == 'P', "primary content lost");

	vt_state_free(st);
	PASS();
}

static void
test_state_altscreen_scrollback(void)
{
	struct vt_state *st;
	struct vt_row *sr;

	TEST("state altscreen scrollback capture");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	vt_state_set_altscreen_scrollback(st, 1);

	/* nothing in scrollback yet */
	ASSERT(vt_buf_scrollback_lines(st->targets[VT_TARGET_PRIMARY]) == 0,
	    "scrollback not empty at start");

	vt_state_altscreen_enter(st);
	vt_state_putchar(st, 'A', 1);
	vt_state_putchar(st, 'L', 1);
	vt_state_putchar(st, 'T', 1);
	vt_state_altscreen_leave(st);

	/* the one non-blank alt row is now history; trailing blanks trimmed. */
	ASSERT(vt_buf_scrollback_lines(st->targets[VT_TARGET_PRIMARY]) == 1,
	    "alt content not captured as one scrollback line");
	sr = vt_buf_scrollback_row(st->targets[VT_TARGET_PRIMARY], -1);
	ASSERT(sr != NULL, "captured scrollback row is NULL");
	ASSERT(sr->cells[0].codepoint == 'A', "captured cell 0 wrong");
	ASSERT(sr->cells[2].codepoint == 'T', "captured cell 2 wrong");

	vt_state_free(st);
	PASS();
}

static void
test_state_altscreen_scrollback_off(void)
{
	struct vt_state *st;

	TEST("state altscreen scrollback off by default");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");

	vt_state_altscreen_enter(st);
	vt_state_putchar(st, 'A', 1);
	vt_state_altscreen_leave(st);

	/* default: alt content is discarded, scrollback untouched. */
	ASSERT(vt_buf_scrollback_lines(st->targets[VT_TARGET_PRIMARY]) == 0,
	    "alt content captured while feature disabled");

	vt_state_free(st);
	PASS();
}

/* background color erase: ECH, EL, and scroll fills must carry the current
 * SGR background color, not revert cleared cells to the terminal default.
 * apps like dialog(1) rely on this to paint solid colored panels. */
static void
test_state_bce(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	struct vt_cell *c;

	TEST("background color erase (ECH/EL/scroll)");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* SGR 44 = background blue (indexed 4), then ECH 10 at column 0 */
	vt_parse_feed(p, "\033[44m\033[10X", strlen("\033[44m\033[10X"));
	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == ' ', "ECH cell not blank");
	ASSERT(c->bg.type == VT_COLOR_INDEXED && c->bg.index == 4,
	    "ECH did not carry the background color");
	/* a cell past the erased span keeps the default background */
	c = vt_buf_cell(st->buf, 0, 20);
	ASSERT(c->bg.type == VT_COLOR_DEFAULT, "ECH erased too far");

	/* EL (erase to end of line) on row 1 also carries the bg */
	vt_parse_feed(p, "\033[2;1H\033[41m\033[K",
	    strlen("\033[2;1H\033[41m\033[K"));
	c = vt_buf_cell(st->buf, 1, 40);
	ASSERT(c->bg.type == VT_COLOR_INDEXED && c->bg.index == 1,
	    "EL did not carry the background color");

	/* a scroll must fill the newly exposed line with the current bg */
	vt_parse_feed(p, "\033[42m\033[24;1H\n", strlen("\033[42m\033[24;1H\n"));
	c = vt_buf_cell(st->buf, 23, 0);
	ASSERT(c->bg.type == VT_COLOR_INDEXED && c->bg.index == 2,
	    "scroll fill did not carry the background color");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_state_cursor_save_restore(void)
{
	struct vt_state *st;

	TEST("state cursor save/restore");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");

	st->cursor_row = 5;
	st->cursor_col = 10;
	st->attrs = VT_ATTR_BOLD;

	vt_state_cursor_save(st);

	st->cursor_row = 0;
	st->cursor_col = 0;
	st->attrs = 0;

	vt_state_cursor_restore(st);

	ASSERT(st->cursor_row == 5, "row not restored");
	ASSERT(st->cursor_col == 10, "col not restored");
	ASSERT(st->attrs & VT_ATTR_BOLD, "attrs not restored");

	vt_state_free(st);
	PASS();
}

static void
test_state_tabs(void)
{
	struct vt_state *st;

	TEST("state tab stops");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");

	/* default tabs every 8 columns */
	ASSERT(vt_state_tab_next(st, 0) == 8, "tab 0 -> 8");
	ASSERT(vt_state_tab_next(st, 7) == 8, "tab 7 -> 8");
	ASSERT(vt_state_tab_next(st, 8) == 16, "tab 8 -> 16");

	/* set custom tab */
	vt_state_tab_set(st, 3);
	ASSERT(vt_state_tab_next(st, 0) == 3, "custom tab at 3");

	/* clear it */
	vt_state_tab_clear(st, 3);
	ASSERT(vt_state_tab_next(st, 0) == 8, "tab back to 8");

	vt_state_free(st);
	PASS();
}

/* ---- parser tests ---- */

static uint32_t printed_chars[64];
static int printed_count;

static void
test_print_cb(void *ctx, uint32_t cp, int width)
{
	(void)ctx;
	(void)width;
	if (printed_count < 64)
		printed_chars[printed_count++] = cp;
}

static uint8_t executed_chars[64];
static int executed_count;

static void
test_execute_cb(void *ctx, uint8_t c)
{
	(void)ctx;
	if (executed_count < 64)
		executed_chars[executed_count++] = c;
}

static int csi_final_char;
static int csi_params[16];
static int csi_nparam;
static int csi_intermed;

static void
test_csi_cb(void *ctx, const int *params, int nparam, int intermed,
    int final)
{
	int i;

	(void)ctx;
	csi_final_char = final;
	csi_intermed = intermed;
	csi_nparam = nparam;
	for (i = 0; i < nparam && i < 16; i++)
		csi_params[i] = params[i];
}

static int esc_intermed;
static int esc_final_char;

static void
test_esc_cb(void *ctx, int intermed, int final)
{
	(void)ctx;
	esc_intermed = intermed;
	esc_final_char = final;
}

static const struct vt_ops test_ops = {
	.print = test_print_cb,
	.execute = test_execute_cb,
	.csi = test_csi_cb,
	.esc = test_esc_cb,
	.osc = NULL,
};

/* DCS callback test state */
static char dcs_data[4096];
static size_t dcs_data_len;
static int dcs_intro;
static int dcs_call_count;

static void
test_dcs_cb(void *ctx, int introducer, const char *data, size_t len)
{
	(void)ctx;
	dcs_intro = introducer;
	if (len > sizeof(dcs_data))
		len = sizeof(dcs_data);
	memcpy(dcs_data, data, len);
	dcs_data_len = len;
	dcs_call_count++;
}

static void
test_parse_printable(void)
{
	struct vt_parse *p;

	TEST("parse printable ASCII");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	printed_count = 0;
	vt_parse_feed(p, "Hello", 5);

	ASSERT(printed_count == 5, "wrong print count");
	ASSERT(printed_chars[0] == 'H', "wrong char 0");
	ASSERT(printed_chars[4] == 'o', "wrong char 4");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_c0_controls(void)
{
	struct vt_parse *p;

	TEST("parse C0 controls");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	executed_count = 0;
	vt_parse_feed(p, "\r\n\t", 3);

	ASSERT(executed_count == 3, "wrong execute count");
	ASSERT(executed_chars[0] == '\r', "wrong control 0");
	ASSERT(executed_chars[1] == '\n', "wrong control 1");
	ASSERT(executed_chars[2] == '\t', "wrong control 2");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_csi_cursor_up(void)
{
	struct vt_parse *p;

	TEST("parse CSI cursor up");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	csi_final_char = 0;
	csi_nparam = 0;
	/* ESC [ 5 A */
	vt_parse_feed(p, "\033[5A", 4);

	ASSERT(csi_final_char == 'A', "wrong final");
	ASSERT(csi_nparam == 1, "wrong nparam");
	ASSERT(csi_params[0] == 5, "wrong param");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_csi_sgr(void)
{
	struct vt_parse *p;

	TEST("parse CSI SGR multiple params");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	csi_final_char = 0;
	csi_nparam = 0;
	/* ESC [ 1 ; 3 1 m -- bold + red fg */
	vt_parse_feed(p, "\033[1;31m", 7);

	ASSERT(csi_final_char == 'm', "wrong final");
	ASSERT(csi_nparam == 2, "wrong nparam");
	ASSERT(csi_params[0] == 1, "param 0 wrong");
	ASSERT(csi_params[1] == 31, "param 1 wrong");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_csi_private(void)
{
	struct vt_parse *p;

	TEST("parse CSI private mode (DECSET)");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	csi_final_char = 0;
	csi_intermed = 0;
	/* ESC [ ? 1 0 4 9 h */
	vt_parse_feed(p, "\033[?1049h", 8);

	ASSERT(csi_final_char == 'h', "wrong final");
	ASSERT(csi_intermed == '?', "wrong intermediate");
	ASSERT(csi_nparam == 1, "wrong nparam");
	ASSERT(csi_params[0] == 1049, "wrong param");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_csi_no_params(void)
{
	struct vt_parse *p;

	TEST("parse CSI with no params");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	csi_final_char = 0;
	csi_nparam = 0;
	/* ESC [ H -- cursor home, no params */
	vt_parse_feed(p, "\033[H", 3);

	ASSERT(csi_final_char == 'H', "wrong final");
	/* default param: -1 (unset) */
	ASSERT(csi_nparam == 1, "should have 1 default param");
	ASSERT(csi_params[0] == -1, "default param should be -1");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_esc_sequence(void)
{
	struct vt_parse *p;

	TEST("parse ESC sequence");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	esc_final_char = 0;
	esc_intermed = 0;
	/* ESC 7 -- save cursor */
	vt_parse_feed(p, "\0337", 2);

	ASSERT(esc_final_char == '7', "wrong final");
	ASSERT(esc_intermed == 0, "should have no intermediate");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_esc_charset(void)
{
	struct vt_parse *p;

	TEST("parse ESC charset designation");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	esc_final_char = 0;
	esc_intermed = 0;
	/* ESC ( 0 -- G0 = line drawing */
	vt_parse_feed(p, "\033(0", 3);

	ASSERT(esc_final_char == '0', "wrong final");
	ASSERT(esc_intermed == '(', "wrong intermediate");

	vt_parse_free(p);
	PASS();
}

static void
test_parse_utf8(void)
{
	struct vt_parse *p;

	TEST("parse UTF-8 multibyte");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");

	printed_count = 0;
	/* U+00E9 = e-acute = C3 A9 */
	vt_parse_feed(p, "\xC3\xA9", 2);

	ASSERT(printed_count == 1, "should produce 1 codepoint");
	ASSERT(printed_chars[0] == 0x00E9, "wrong codepoint");

	vt_parse_free(p);
	PASS();
}

/* ---- DCS passthrough tests ---- */

static void
test_dcs_basic_esc_st(void)
{
	struct vt_parse *p;

	TEST("DCS terminated by ESC backslash");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_dcs_cb(p, test_dcs_cb, NULL);

	dcs_call_count = 0;
	dcs_data_len = 0;
	/* ESC P q #0;2;0;0;0 ESC \ */
	vt_parse_feed(p, "\033Pq#0;2;0;0;0\033\\", 16);

	ASSERT(dcs_call_count == 1, "callback should fire once");
	ASSERT(dcs_intro == 'P', "introducer should be 'P'");
	ASSERT(dcs_data_len == 11, "wrong data length");
	ASSERT(memcmp(dcs_data, "q#0;2;0;0;0", 11) == 0,
	    "wrong data content");

	vt_parse_free(p);
	PASS();
}

static void
test_dcs_basic_9c(void)
{
	struct vt_parse *p;

	TEST("DCS terminated by 0x9C");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_dcs_cb(p, test_dcs_cb, NULL);

	dcs_call_count = 0;
	dcs_data_len = 0;
	/* 0x9C is NOT treated as ST in UTF-8 mode -- it collides
	 * with valid UTF-8 continuation bytes.  the byte is
	 * accumulated as data; ESC \ is needed to terminate. */
	vt_parse_feed(p, "\033Phello\x9C", 8);

	ASSERT(dcs_call_count == 0, "0x9C should not terminate DCS");

	/* now terminate properly with ESC \ */
	vt_parse_feed(p, "\033\\", 2);
	ASSERT(dcs_call_count == 1, "ESC \\ should terminate DCS");
	ASSERT(dcs_intro == 'P', "introducer should be 'P'");
	ASSERT(dcs_data_len == 6, "data should include 0x9C byte");
	ASSERT(memcmp(dcs_data, "hello\x9C", 6) == 0, "wrong content");

	vt_parse_free(p);
	PASS();
}

static void
test_dcs_no_callback(void)
{
	struct vt_parse *p;

	TEST("DCS without callback does not crash");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	/* no dcs_cb set -- should silently consume */

	vt_parse_feed(p, "\033Pdata\033\\", 8);

	/* just verify parser returns to ground */
	printed_count = 0;
	vt_parse_feed(p, "A", 1);
	ASSERT(printed_count == 1, "parser stuck after DCS");
	ASSERT(printed_chars[0] == 'A', "wrong char after DCS");

	vt_parse_free(p);
	PASS();
}

static void
test_dcs_apc(void)
{
	struct vt_parse *p;

	TEST("APC sequence passthrough");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_dcs_cb(p, test_dcs_cb, NULL);

	dcs_call_count = 0;
	/* ESC _ (APC) test ESC \ */
	vt_parse_feed(p, "\033_test\033\\", 9);

	ASSERT(dcs_call_count == 1, "callback should fire");
	ASSERT(dcs_intro == '_', "introducer should be '_'");
	ASSERT(dcs_data_len == 4, "wrong length");

	vt_parse_free(p);
	PASS();
}

static void
test_dcs_empty(void)
{
	struct vt_parse *p;

	TEST("DCS empty payload not emitted");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_dcs_cb(p, test_dcs_cb, NULL);

	dcs_call_count = 0;
	/* ESC P ESC \ -- empty DCS */
	vt_parse_feed(p, "\033P\033\\", 4);

	ASSERT(dcs_call_count == 0, "empty DCS should not fire callback");

	vt_parse_free(p);
	PASS();
}

/* ---- OSC observation callback ---- */

static char osc_cb_data[4096];
static size_t osc_cb_len;
static int osc_cb_count;

static void
test_osc_cb(void *ctx, const char *data, size_t len)
{
	(void)ctx;
	if (len > sizeof(osc_cb_data))
		len = sizeof(osc_cb_data);
	memcpy(osc_cb_data, data, len);
	osc_cb_len = len;
	osc_cb_count++;
}

static void
test_osc_cb_notify(void)
{
	struct vt_parse *p;

	TEST("OSC callback observes notification payloads");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_osc_cb(p, test_osc_cb, NULL);

	/* OSC 9 simple notification, BEL-terminated */
	osc_cb_count = 0;
	osc_cb_len = 0;
	vt_parse_feed(p, "\033]9;hello\007", 10);
	ASSERT(osc_cb_count == 1, "callback should fire once");
	ASSERT(osc_cb_len == 7, "wrong payload length");
	ASSERT(memcmp(osc_cb_data, "9;hello", 7) == 0, "wrong payload");

	/* OSC 99 kitty notification, ST-terminated */
	osc_cb_count = 0;
	vt_parse_feed(p, "\033]99;i=1;done\033\\", 15);
	ASSERT(osc_cb_count == 1, "callback should fire for OSC 99");
	ASSERT(memcmp(osc_cb_data, "99;i=1;done", 11) == 0,
	    "wrong OSC 99 payload");

	vt_parse_free(p);
	PASS();
}

/* Large-OSC capture: records only length and boundary bytes so it can
 * observe payloads far larger than the small fixed callback buffer above. */
static size_t osc_big_len;
static char osc_big_first, osc_big_last;

static void
test_osc_big_cb(void *ctx, const char *data, size_t len)
{
	(void)ctx;
	osc_big_len = len;
	osc_big_first = len ? data[0] : 0;
	osc_big_last = len ? data[len - 1] : 0;
}

static void
test_osc_large(void)
{
	struct vt_parse *p;
	char *seq;
	size_t body = 60000;		/* base64 body, well past the old 4 KB */
	size_t i, off;

	TEST("OSC 52 larger than the old 4 KB cap forwards in full");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_osc_cb(p, test_osc_big_cb, NULL);

	/* build ESC ] 52;c;<body> BEL */
	seq = malloc(6 + 5 + body + 1);
	ASSERT(seq != NULL, "alloc failed");
	off = 0;
	memcpy(seq + off, "\033]52;c;", 7);
	off += 7;
	for (i = 0; i < body; i++)
		seq[off++] = (char)('A' + (i % 26));
	seq[off++] = '\007';

	osc_big_len = 0;
	vt_parse_feed(p, seq, off);
	/* payload is "52;c;" (5) + body, with the leading ESC ] and the BEL
	 * consumed as framing */
	ASSERT(osc_big_len == 5 + body, "large OSC payload truncated");
	ASSERT(osc_big_first == '5', "payload should start at the number");
	ASSERT(osc_big_last == (char)('A' + ((body - 1) % 26)),
	    "payload tail wrong");

	free(seq);
	vt_parse_free(p);
	PASS();
}

static void
test_osc_capped(void)
{
	struct vt_parse *p;
	char *seq;
	size_t body = 400000;		/* deliberately past VT_OSC_MAX */
	size_t off;

	TEST("an oversized OSC is capped, not overrun");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_osc_cb(p, test_osc_big_cb, NULL);

	seq = malloc(2 + body + 1);
	ASSERT(seq != NULL, "alloc failed");
	seq[0] = '\033';
	seq[1] = ']';
	memset(seq + 2, 'Z', body);
	seq[2 + body] = '\007';
	off = 2 + body + 1;

	/* The shared tokenizer drops an over-long OSC whole rather than
	 * forwarding a truncated one, so the callback never fires. */
	osc_big_len = 1;
	vt_parse_feed(p, seq, off);
	ASSERT(osc_big_len == 1, "oversized OSC must be dropped, not overrun");

	free(seq);
	vt_parse_free(p);
	PASS();
}

static void
test_dcs_normal_after(void)
{
	struct vt_parse *p;

	TEST("normal input resumes after DCS");
	p = vt_parse_new(&test_ops, NULL);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_set_dcs_cb(p, test_dcs_cb, NULL);

	printed_count = 0;
	dcs_call_count = 0;
	vt_parse_feed(p, "\033Pdata\033\\XY", 11);

	ASSERT(dcs_call_count == 1, "DCS should fire");
	ASSERT(printed_count == 2, "should print X and Y");
	ASSERT(printed_chars[0] == 'X', "first char wrong");
	ASSERT(printed_chars[1] == 'Y', "second char wrong");

	vt_parse_free(p);
	PASS();
}

/* ---- integrated parser + state tests ---- */

static void
test_integrated_cursor_movement(void)
{
	struct vt_state *st;
	struct vt_parse *p;

	TEST("integrated: cursor movement");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* ESC [ 5 ; 1 0 H -- cursor to row 5, col 10 */
	vt_parse_feed(p, "\033[5;10H", 7);
	ASSERT(st->cursor_row == 4, "row should be 4 (0-based)");
	ASSERT(st->cursor_col == 9, "col should be 9 (0-based)");

	/* ESC [ 3 A -- up 3 */
	vt_parse_feed(p, "\033[3A", 4);
	ASSERT(st->cursor_row == 1, "row should be 1 after up 3");

	/* ESC [ 2 B -- down 2 */
	vt_parse_feed(p, "\033[2B", 4);
	ASSERT(st->cursor_row == 3, "row should be 3 after down 2");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_integrated_erase(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	struct vt_cell *c;

	TEST("integrated: erase line");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* print some text */
	vt_parse_feed(p, "Hello World", 11);

	/* move to col 5 */
	vt_parse_feed(p, "\033[1;6H", 6);

	/* erase to end of line */
	vt_parse_feed(p, "\033[K", 3);

	/* cols 0-4 should still have text */
	c = vt_buf_cell(st->buf, 0, 4);
	ASSERT(c->codepoint == 'o', "col 4 should be 'o'");

	/* col 5 should be erased */
	c = vt_buf_cell(st->buf, 0, 5);
	ASSERT(c->codepoint == ' ', "col 5 should be blank");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_integrated_sgr(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	struct vt_cell *c;

	TEST("integrated: SGR attributes");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* bold + red fg */
	vt_parse_feed(p, "\033[1;31mX", 8);

	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == 'X', "wrong char");
	ASSERT(c->attrs & VT_ATTR_BOLD, "not bold");
	ASSERT(c->fg.type == VT_COLOR_INDEXED, "not indexed color");
	ASSERT(c->fg.index == 1, "not red (index 1)");

	/* reset */
	vt_parse_feed(p, "\033[0mY", 5);
	c = vt_buf_cell(st->buf, 0, 1);
	ASSERT(c->codepoint == 'Y', "wrong char after reset");
	ASSERT(c->attrs == 0, "attrs not reset");
	ASSERT(c->fg.type == VT_COLOR_DEFAULT, "fg not default");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_integrated_scroll_region(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	struct vt_cell *c;

	TEST("integrated: scroll region");
	st = vt_state_new(5, 10, 0);
	ASSERT(st != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* put markers on rows */
	vt_parse_feed(p, "\033[1;1H0\033[2;1H1\033[3;1H2\033[4;1H3\033[5;1H4",
	    5 * 7);

	/* set scroll region to rows 2-4 (1-based) */
	vt_parse_feed(p, "\033[2;4r", 6);

	/* cursor to row 4 (bottom of scroll region) */
	vt_parse_feed(p, "\033[4;1H", 6);

	/* LF should scroll within region */
	vt_parse_feed(p, "\n", 1);

	/* row 0 (outside region) should be untouched */
	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == '0', "row 0 should be untouched");

	/* row 4 (outside region) should be untouched */
	c = vt_buf_cell(st->buf, 4, 0);
	ASSERT(c->codepoint == '4', "row 4 should be untouched");

	/* row 1 should now have what was on row 2 */
	c = vt_buf_cell(st->buf, 1, 0);
	ASSERT(c->codepoint == '2', "row 1 should have old row 2");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

/* a LF/IND/RI issued while the cursor sits outside the scroll region must
 * move the cursor within the physical screen without scrolling the region.
 * only the bottom (or top) margin triggers a scroll.  regression for a bug
 * where a below-region LF yanked the cursor up to scroll_bot-1 and scrolled,
 * misplacing a protected status/input line. */
static void
test_index_outside_region(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	struct vt_cell *c;

	TEST("index outside scroll region does not scroll");
	st = vt_state_new(5, 10, 0);
	ASSERT(st != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* markers 0..4 on each row */
	vt_parse_feed(p, "\033[1;1H0\033[2;1H1\033[3;1H2\033[4;1H3\033[5;1H4",
	    5 * 7);

	/* region rows 2-3 (1-based); rows 1, 4, 5 are outside it */
	vt_parse_feed(p, "\033[2;3r", 6);

	/* cursor to row 4 (1-based) -- below the region, room to descend */
	vt_parse_feed(p, "\033[4;1H", 6);
	vt_parse_feed(p, "\n", 1);
	ASSERT(st->cursor_row == 4, "LF below region should move cursor down");

	/* region and the outside rows must be untouched */
	c = vt_buf_cell(st->buf, 1, 0);
	ASSERT(c->codepoint == '1', "region row 1 must not scroll");
	c = vt_buf_cell(st->buf, 2, 0);
	ASSERT(c->codepoint == '2', "region row 2 must not scroll");
	c = vt_buf_cell(st->buf, 3, 0);
	ASSERT(c->codepoint == '3', "row 3 must not scroll");
	c = vt_buf_cell(st->buf, 4, 0);
	ASSERT(c->codepoint == '4', "row 4 must not scroll");

	/* another LF at the physical bottom stays put, still no scroll */
	vt_parse_feed(p, "\n", 1);
	ASSERT(st->cursor_row == 4, "LF at physical bottom stays put");
	c = vt_buf_cell(st->buf, 2, 0);
	ASSERT(c->codepoint == '2', "region must still not scroll");

	/* RI above the region moves up without scrolling */
	vt_parse_feed(p, "\033[3;4r", 6);	/* region rows 3-4 (1-based) */
	vt_parse_feed(p, "\033[2;1H", 6);	/* row 2 -- above the region */
	vt_parse_feed(p, "\033M", 2);		/* RI */
	ASSERT(st->cursor_row == 0, "RI above region should move cursor up");
	c = vt_buf_cell(st->buf, 2, 0);
	ASSERT(c->codepoint == '2', "RI above region must not scroll");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_integrated_altscreen(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	struct vt_cell *c;

	TEST("integrated: alt screen via DECSET/DECRST");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* write on primary */
	vt_parse_feed(p, "Primary", 7);

	/* enter alt screen */
	vt_parse_feed(p, "\033[?1049h", 8);
	ASSERT(st->modes & VT_MODE_ALTSCREEN, "not in alt screen");

	/* alt should be blank */
	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == ' ', "alt not blank");

	/* leave alt screen */
	vt_parse_feed(p, "\033[?1049l", 8);
	ASSERT(!(st->modes & VT_MODE_ALTSCREEN), "still in alt screen");

	/* primary content preserved */
	c = vt_buf_cell(st->buf, 0, 0);
	ASSERT(c->codepoint == 'P', "primary content lost");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_integrated_cursor_shape(void)
{
	struct vt_state *st;
	struct vt_parse *p;

	TEST("integrated: DECSCUSR cursor shape");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	ASSERT(st->cursor_shape == 0, "default shape not 0");

	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* CSI 5 SP q -> blinking bar */
	vt_parse_feed(p, "\033[5 q", 5);
	ASSERT(st->cursor_shape == 5, "shape not 5 (blinking bar)");

	/* CSI 2 SP q -> steady block */
	vt_parse_feed(p, "\033[2 q", 5);
	ASSERT(st->cursor_shape == 2, "shape not 2 (steady block)");

	/* CSI 0 SP q -> default */
	vt_parse_feed(p, "\033[0 q", 5);
	ASSERT(st->cursor_shape == 0, "shape not 0 (default)");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

/* read one reply written to the pipe; returns NUL-terminated in buf */
static ssize_t
read_reply(int fd, char *buf, size_t cap)
{
	ssize_t r = read(fd, buf, cap - 1);

	if (r < 0)
		r = 0;
	buf[r] = '\0';
	return r;
}

static void
test_keyboard_query(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	int fds[2];
	char buf[32];

	TEST("keyboard protocol query replies");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");
	ASSERT(pipe(fds) == 0, "pipe failed");
	/* non-blocking so a missing reply fails instead of hanging */
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	vt_state_set_reply_fd(st, fds[1]);

	/* CSI ? u with no flags set -> CSI ? 0 u */
	vt_parse_feed(p, "\033[?u", 4);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(strcmp(buf, "\033[?0u") == 0, "kitty reply not flags 0");

	/* enable kitty flags, then query -> CSI ? 1 u */
	vt_parse_feed(p, "\033[>1u", 5);
	vt_parse_feed(p, "\033[?u", 4);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(strcmp(buf, "\033[?1u") == 0, "kitty reply not flags 1");

	/* XTQMODKEYS query, default off -> CSI > 4 ; 0 m */
	vt_parse_feed(p, "\033[?4m", 5);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(strcmp(buf, "\033[>4;0m") == 0, "modkeys reply not 0");

	/* enable modifyOtherKeys=2, then query -> CSI > 4 ; 2 m */
	vt_parse_feed(p, "\033[>4;2m", 7);
	vt_parse_feed(p, "\033[?4m", 5);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(strcmp(buf, "\033[>4;2m") == 0, "modkeys reply not 2");

	close(fds[0]);
	close(fds[1]);
	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

/* a 400x120 PNG's first 29 bytes, as a program would send them in the
 * first chunk of a direct (t=d) transfer */
#define PNG_HEAD_B64 "iVBORw0KGgoAAAANSUhEUgAAAZAAAAB4CAYAAAA="
static const unsigned char png_head[] = {
	0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
	0, 0, 0, 13, 'I', 'H', 'D', 'R',
	0, 0, 1, 0x90, 0, 0, 0, 0x78, 8, 6, 0, 0, 0,
};

static int bell_rings;

static void
count_bell(void *ctx)
{
	*(int *)ctx += 1;
}

static void
test_bell_cb(void)
{
	struct vt_state *st;
	struct vt_parse *p;

	TEST("BEL reaches the bell callback");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* no callback: BEL is swallowed without harm */
	vt_parse_feed(p, "a\ab", 3);
	ASSERT(st->cursor_col == 2, "BEL moved the cursor");

	bell_rings = 0;
	vt_state_set_bell_cb(st, count_bell, &bell_rings);
	vt_parse_feed(p, "\a\a", 2);
	ASSERT(bell_rings == 2, "bell count wrong");
	ASSERT(st->cursor_col == 2, "BEL moved the cursor with a callback");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_kgfx_image_size(void)
{
	struct vt_state *st;
	char tmpl[] = "/tmp/vtpngXXXXXX";
	char cmd[256];
	int w = 0, h = 0, fd;

	TEST("kitty graphics image size from keys or PNG header");

	/* explicit keys win, whatever the payload */
	ASSERT(vt_kgfx_image_size("Ga=T,f=100,s=10,v=20;" PNG_HEAD_B64,
	    21 + sizeof(PNG_HEAD_B64) - 1, &w, &h) == 0, "keys not read");
	ASSERT(w == 10 && h == 20, "keys wrong");

	/* a PNG without keys: the header has the size */
	w = h = 0;
	ASSERT(vt_kgfx_image_size("Ga=T,f=100;" PNG_HEAD_B64,
	    11 + sizeof(PNG_HEAD_B64) - 1, &w, &h) == 0, "header not read");
	ASSERT(w == 400 && h == 120, "header size wrong");

	/* a raw format without keys cannot be sized; nor can a compressed
	 * PNG, or a payload that is not a PNG */
	w = h = 0;
	ASSERT(vt_kgfx_image_size("Ga=T,f=32;" PNG_HEAD_B64,
	    10 + sizeof(PNG_HEAD_B64) - 1, &w, &h) == -1, "sized raw data");
	ASSERT(vt_kgfx_image_size("Ga=T,f=100,o=z;" PNG_HEAD_B64,
	    15 + sizeof(PNG_HEAD_B64) - 1, &w, &h) == -1,
	    "sized compressed data");
	ASSERT(vt_kgfx_image_size("Ga=T,f=100;AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
	    43, &w, &h) == -1, "sized a non-PNG");
	ASSERT(vt_kgfx_image_size("Ga=T,f=100;iVBORw0K", 19, &w, &h) == -1,
	    "sized a truncated header");
	ASSERT(w == 0 && h == 0, "failure touched the outputs");

	/* a file transfer: the header is read from the named file */
	fd = mkstemp(tmpl);
	ASSERT(fd >= 0, "mkstemp failed");
	ASSERT(write(fd, png_head, sizeof(png_head)) == sizeof(png_head),
	    "write failed");
	close(fd);
	{
		/* base64 of the path, by hand */
		const char *tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
		    "abcdefghijklmnopqrstuvwxyz0123456789+/";
		size_t i, len = strlen(tmpl), o;

		o = (size_t)snprintf(cmd, sizeof(cmd), "Ga=T,f=100,t=f;");
		for (i = 0; i < len; i += 3) {
			unsigned long v = (unsigned long)(unsigned char)tmpl[i] << 16;

			if (i + 1 < len)
				v |= (unsigned long)(unsigned char)tmpl[i + 1] << 8;
			if (i + 2 < len)
				v |= (unsigned char)tmpl[i + 2];
			cmd[o++] = tab[(v >> 18) & 63];
			cmd[o++] = tab[(v >> 12) & 63];
			cmd[o++] = i + 1 < len ? tab[(v >> 6) & 63] : '=';
			cmd[o++] = i + 2 < len ? tab[v & 63] : '=';
		}
		cmd[o] = '\0';
		ASSERT(vt_kgfx_image_size(cmd, o, &w, &h) == 0,
		    "file header not read");
		ASSERT(w == 400 && h == 120, "file size wrong");
	}
	unlink(tmpl);

	/* cursor accounting uses the header size: 120px tall at 20px cells
	 * is 6 rows, so the cursor moves down 5 */
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	snprintf(cmd, sizeof(cmd), "Ga=T,f=100;%s", PNG_HEAD_B64);
	vt_kgfx_account(st, cmd, strlen(cmd), 10, 20);
	ASSERT(st->cursor_row == 5, "row not advanced from header size");
	ASSERT(st->cursor_col == 40, "col not advanced from header size");
	vt_state_free(st);
	PASS();
}

static void
test_term_color_query(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	int fds[2];
	char buf[96];

	TEST("OSC 10/11 color query replies");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");
	ASSERT(pipe(fds) == 0, "pipe failed");
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	vt_state_set_reply_fd(st, fds[1]);

	/* unknown colors: no reply at all */
	vt_parse_feed(p, "\033]11;?\033\\", 8);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(buf[0] == '\0', "replied without a known color");

	vt_state_set_term_colors(st, "rgb:ffff/ffff/ffff",
	    "rgb:158e/193a/1e75");
	vt_parse_feed(p, "\033]11;?\033\\", 8);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(strcmp(buf, "\033]11;rgb:158e/193a/1e75\033\\") == 0,
	    "bg reply wrong");
	vt_parse_feed(p, "\033]10;?\a", 7);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(strcmp(buf, "\033]10;rgb:ffff/ffff/ffff\033\\") == 0,
	    "fg reply wrong");

	/* a set request is not a query */
	vt_parse_feed(p, "\033]11;#000000\033\\", 14);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(buf[0] == '\0', "replied to a set request");

	/* one color may be known without the other */
	vt_state_set_term_colors(st, NULL, "rgb:0000/0000/0000");
	vt_parse_feed(p, "\033]10;?\033\\", 8);
	read_reply(fds[0], buf, sizeof(buf));
	ASSERT(buf[0] == '\0', "replied for an unknown fg");

	close(fds[0]);
	close(fds[1]);
	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_keyboard_stack(void)
{
	struct vt_state *st;
	struct vt_parse *p;
	int i;

	TEST("kitty keyboard flag stack");
	st = vt_state_new(24, 80, 100);
	ASSERT(st != NULL, "state new failed");
	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* nested pushes; current flags track the top of stack */
	vt_parse_feed(p, "\033[>1u", 5);
	ASSERT(st->kitty_kbd_flags == 1, "push 1 not effective");
	vt_parse_feed(p, "\033[>5u", 5);
	ASSERT(st->kitty_kbd_flags == 5, "push 5 not effective");
	ASSERT(st->kitty_kbd_depth == 2, "depth not 2");

	/* pop one restores the previous level, not 0 */
	vt_parse_feed(p, "\033[<u", 4);
	ASSERT(st->kitty_kbd_flags == 1, "pop did not restore previous");
	ASSERT(st->kitty_kbd_depth == 1, "depth not 1 after pop");

	/* set-bits / clear-bits modify the top entry in place */
	vt_parse_feed(p, "\033[=4;2u", 7);	/* set bit 4 -> 5 */
	ASSERT(st->kitty_kbd_flags == 5, "set-bits wrong");
	vt_parse_feed(p, "\033[=1;3u", 7);	/* clear bit 1 -> 4 */
	ASSERT(st->kitty_kbd_flags == 4, "clear-bits wrong");

	/* multi-entry pop, then pop past empty leaves 0 */
	vt_parse_feed(p, "\033[>7u", 5);
	vt_parse_feed(p, "\033[<2u", 5);
	ASSERT(st->kitty_kbd_depth == 0, "depth not 0 after pop 2");
	ASSERT(st->kitty_kbd_flags == 0, "flags not 0 when empty");
	vt_parse_feed(p, "\033[<9u", 5);
	ASSERT(st->kitty_kbd_depth == 0, "over-pop went negative");

	/* overflow drops the oldest entry, never overruns the stack */
	for (i = 0; i < VT_KITTY_KBD_STACK_MAX + 4; i++)
		vt_parse_feed(p, "\033[>1u", 5);
	ASSERT(st->kitty_kbd_depth == VT_KITTY_KBD_STACK_MAX,
	    "depth exceeded stack max");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

static void
test_integrated_tbc(void)
{
	struct vt_state *st;
	struct vt_parse *p;

	TEST("integrated: TBC tab clear");
	st = vt_state_new(24, 80, 0);
	ASSERT(st != NULL, "state new failed");
	p = vt_parse_new(vt_ops_default(), st);
	ASSERT(p != NULL, "parse new failed");

	/* default stops every 8 columns */
	vt_parse_feed(p, "\r\t", 2);
	ASSERT(st->cursor_col == 8, "default tab not at 8");

	/* TBC 0 clears the stop under the cursor */
	vt_parse_feed(p, "\033[0g\r\t", 6);
	ASSERT(st->cursor_col == 16, "TBC 0 did not clear stop at 8");

	/* TBC 3 clears every stop, so HT runs to the right margin */
	vt_parse_feed(p, "\033[3g\r\t", 6);
	ASSERT(st->cursor_col == 79, "TBC 3 left tab stops behind");

	/* a stop set afterwards is the only one left */
	vt_parse_feed(p, "\r", 1);
	vt_parse_feed(p, "\033[5G\033H", 7);	/* CHA col 5, HTS */
	vt_parse_feed(p, "\r\t", 2);
	ASSERT(st->cursor_col == 4, "HTS after TBC 3 not honored");

	/* RIS restores the defaults */
	vt_parse_feed(p, "\033c", 2);
	vt_parse_feed(p, "\r\t", 2);
	ASSERT(st->cursor_col == 8, "RIS did not restore default stops");

	vt_parse_free(p);
	vt_state_free(st);
	PASS();
}

/* ---- dump round trip ---- */

struct dump_buf {
	char	data[65536];
	size_t	len;
};

static void
dump_collect(void *ctx, const char *data, size_t len)
{
	struct dump_buf *db = ctx;

	if (db->len + len <= sizeof(db->data)) {
		memcpy(db->data + db->len, data, len);
		db->len += len;
	}
}

/* dump a and replay it into b.  returns 0 on success. */
static int
dump_replay(struct vt_state *a, struct vt_state *b)
{
	static struct dump_buf db;
	struct vt_parse *p;

	db.len = 0;
	vt_state_dump(a, dump_collect, &db);

	p = vt_parse_new(vt_ops_default(), b);
	if (!p)
		return -1;
	vt_parse_feed(p, db.data, db.len);
	vt_parse_free(p);
	return 0;
}

/* compare the visible grids of two states cell by cell */
static int
grids_match(struct vt_state *a, struct vt_state *b)
{
	int rows = vt_buf_rows(a->buf);
	int cols = vt_buf_cols(a->buf);
	int row, col;

	if (vt_buf_rows(b->buf) != rows || vt_buf_cols(b->buf) != cols)
		return 0;

	for (row = 0; row < rows; row++) {
		for (col = 0; col < cols; col++) {
			struct vt_cell *ca = vt_buf_cell(a->buf, row, col);
			struct vt_cell *cb = vt_buf_cell(b->buf, row, col);

			if (!ca || !cb)
				return 0;
			if (ca->codepoint != cb->codepoint)
				return 0;
			if (ca->attrs != cb->attrs)
				return 0;
			if (ca->fg.type != cb->fg.type ||
			    ca->bg.type != cb->bg.type)
				return 0;
			if (ca->fg.type == VT_COLOR_INDEXED &&
			    ca->fg.index != cb->fg.index)
				return 0;
			if (ca->bg.type == VT_COLOR_INDEXED &&
			    ca->bg.index != cb->bg.index)
				return 0;
		}
	}
	return 1;
}

static void
test_dump_roundtrip(void)
{
	struct vt_state *a, *b;
	struct vt_parse *p;

	TEST("dump: round trip preserves the grid");
	a = vt_state_new(6, 20, 0);
	b = vt_state_new(6, 20, 0);
	ASSERT(a != NULL && b != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), a);
	ASSERT(p != NULL, "parse new failed");

	/* styled text followed by plain text on the same row, then a row
	 * that is plain from the start.  before the style-tracking fix the
	 * plain cells inherit underline|reverse from "fancy". */
	vt_parse_feed(p, "\033[4;7mfancy\033[0m tail\r\nplain", 27);
	/* a background colour left open at the end of a row */
	vt_parse_feed(p, "\r\n\033[41mred\033[0m rest", 19);
	vt_parse_free(p);

	ASSERT(dump_replay(a, b) == 0, "dump replay failed");
	ASSERT(grids_match(a, b), "replayed grid differs from original");

	vt_state_free(a);
	vt_state_free(b);
	PASS();
}

static void
test_dump_cursor_state(void)
{
	struct vt_state *a, *b;
	struct vt_parse *p;

	TEST("dump: round trip preserves cursor state");
	a = vt_state_new(6, 20, 0);
	b = vt_state_new(6, 20, 0);
	ASSERT(a != NULL && b != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), a);
	ASSERT(p != NULL, "parse new failed");

	/* hidden cursor, steady bar shape, parked away from the origin */
	vt_parse_feed(p, "\033[?25l\033[6 q\033[3;7H", 17);
	vt_parse_free(p);

	ASSERT(dump_replay(a, b) == 0, "dump replay failed");
	ASSERT(b->cursor_row == a->cursor_row, "cursor row not restored");
	ASSERT(b->cursor_col == a->cursor_col, "cursor col not restored");
	ASSERT((b->modes & VT_MODE_CURSOR_VIS) ==
	    (a->modes & VT_MODE_CURSOR_VIS), "cursor visibility lost");
	ASSERT(b->cursor_shape == a->cursor_shape, "cursor shape lost");

	vt_state_free(a);
	vt_state_free(b);
	PASS();
}

static void
test_dump_altscreen(void)
{
	struct vt_state *a, *b;
	struct vt_parse *p;

	TEST("dump: round trip on the alt screen");
	a = vt_state_new(6, 20, 0);
	b = vt_state_new(6, 20, 0);
	ASSERT(a != NULL && b != NULL, "state new failed");

	p = vt_parse_new(vt_ops_default(), a);
	ASSERT(p != NULL, "parse new failed");

	vt_parse_feed(p, "primary\033[?1049h", 15);
	vt_parse_feed(p, "\033[32malt\033[0m text", 16);
	vt_parse_free(p);

	ASSERT(dump_replay(a, b) == 0, "dump replay failed");
	ASSERT(b->modes & VT_MODE_ALTSCREEN, "replay not on alt screen");
	ASSERT(grids_match(a, b), "replayed alt grid differs");

	vt_state_free(a);
	vt_state_free(b);
	PASS();
}

static void
test_dump_bracketed_paste(void)
{
	struct vt_state *a, *b, *c;
	struct vt_parse *p;

	TEST("dump: bracketed-paste mode survives a replay");
	a = vt_state_new(6, 20, 0);
	b = vt_state_new(6, 20, 0);
	c = vt_state_new(6, 20, 0);
	ASSERT(a != NULL && b != NULL && c != NULL, "state new failed");

	/* child turned bracketed paste on: a client's replay must carry it,
	 * or a paste it forwards is stripped of its \033[200~/201~ markers. */
	p = vt_parse_new(vt_ops_default(), a);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_feed(p, "\033[?2004h", 8);
	vt_parse_free(p);
	ASSERT(a->modes & VT_MODE_BRACKETPASTE, "2004h did not set the mode");
	ASSERT(dump_replay(a, b) == 0, "dump replay failed");
	ASSERT(b->modes & VT_MODE_BRACKETPASTE, "replay lost bracketed paste");

	/* and the off state replays as off, not left stale on */
	p = vt_parse_new(vt_ops_default(), a);
	ASSERT(p != NULL, "parse new failed");
	vt_parse_feed(p, "\033[?2004l", 8);
	vt_parse_free(p);
	ASSERT(!(a->modes & VT_MODE_BRACKETPASTE), "2004l did not clear mode");
	ASSERT(dump_replay(a, c) == 0, "dump replay failed");
	ASSERT(!(c->modes & VT_MODE_BRACKETPASTE),
	    "replay left bracketed paste stale on");

	vt_state_free(a);
	vt_state_free(b);
	vt_state_free(c);
	PASS();
}

/* ---- main ---- */

int
main(void)
{
	rune_width_init();

	printf("libvt tests:\n");

	/* buffer */
	test_buf_new_free();
	test_buf_cell_access();
	test_buf_scroll_up();
	test_buf_scroll_down();
	test_buf_resize();

	/* state */
	test_state_new_free();
	test_state_putchar();
	test_state_autowrap();
	test_state_altscreen();
	test_state_altscreen_scrollback();
	test_state_altscreen_scrollback_off();
	test_state_bce();
	test_state_cursor_save_restore();
	test_state_tabs();

	/* parser (isolated) */
	test_parse_printable();
	test_parse_c0_controls();
	test_parse_csi_cursor_up();
	test_parse_csi_sgr();
	test_parse_csi_private();
	test_parse_csi_no_params();
	test_parse_esc_sequence();
	test_parse_esc_charset();
	test_parse_utf8();

	/* DCS passthrough */
	test_dcs_basic_esc_st();
	test_dcs_basic_9c();
	test_dcs_no_callback();
	test_dcs_apc();
	test_dcs_empty();
	test_dcs_normal_after();
	test_osc_cb_notify();
	test_osc_large();
	test_osc_capped();

	/* integrated */
	test_integrated_cursor_movement();
	test_integrated_erase();
	test_integrated_sgr();
	test_integrated_scroll_region();
	test_index_outside_region();
	test_integrated_altscreen();
	test_integrated_cursor_shape();
	test_integrated_tbc();
	test_keyboard_query();
	test_term_color_query();
	test_kgfx_image_size();
	test_bell_cb();
	test_keyboard_stack();

	/* screen dump */
	test_dump_roundtrip();
	test_dump_cursor_state();
	test_dump_altscreen();
	test_dump_bracketed_paste();

	printf("\n%d tests, %d failures\n", test_count, fail_count);
	return fail_count ? 1 : 0;
}
