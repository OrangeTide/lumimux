/* test_input.c : simulate attach input dispatch to find timing bugs */
/* Copyright (c) 2026 Jon Mayo
 * Licensed under MIT-0 OR PUBLIC DOMAIN */

#include "keys.h"
#include "tkbd.h"

#include <stdio.h>
#include <string.h>

static int test_count, fail_count;

#define TEST(name) do { test_count++; printf("  %s ... ", (name)); } while (0)
#define PASS() do { printf("ok\n"); } while (0)
#define FAIL(msg) do { printf("FAIL: %s\n", (msg)); fail_count++; } while (0)
#define ASSERT(cond, msg) do { if (!(cond)) { FAIL(msg); return; } } while (0)

/* ---- simulated attach state ---- */

static struct keys *keybinds;
static int menu_visible;

/* log of dispatched actions */
#define MAX_LOG 64
static enum keys_action action_log[MAX_LOG];
static int action_count;

static int menu_show_count;
static int menu_hide_count;
static int forward_count;	/* bytes forwarded to PTY */

static void
reset_state(void)
{
	keys_default(keybinds);
	keys_reset(keybinds);
	menu_visible = 0;
	action_count = 0;
	menu_show_count = 0;
	menu_hide_count = 0;
	forward_count = 0;
}

/* simulated menu_show */
static void
sim_menu_show(void)
{
	menu_visible = 1;
	menu_show_count++;
}

/* simulated menu_hide */
static void
sim_menu_hide(void)
{
	menu_visible = 0;
	menu_hide_count++;
}

/* simulated dispatch_action */
static void
sim_dispatch_action(enum keys_action action)
{
	if (action_count < MAX_LOG)
		action_log[action_count++] = action;
}

/* simulated menu_input -- replicates prefix_menu.c logic */
static void
sim_menu_input(const struct tkbd_seq *seq)
{
	enum keys_action action;

	if (seq->type == TKBD_MOUSE)
		return;

	switch (seq->key) {
	case TKBD_KEY_UP:
	case TKBD_KEY_DOWN:
	case TKBD_KEY_RIGHT:
	case TKBD_KEY_ENTER:
	case TKBD_KEY_LEFT:
	case TKBD_KEY_ESC:
		keys_reset(keybinds);
		sim_menu_hide();
		return;
	default:
		break;
	}

	if (seq->ch < 256) {
		action = keys_get_binding(keybinds, (uint8_t)seq->ch);
		if (action != KEYS_ACTION_NONE) {
			keys_reset(keybinds);
			sim_menu_hide();
			sim_dispatch_action(action);
			return;
		}
	}

	keys_reset(keybinds);
	sim_menu_hide();
}

/* simulated dispatch_input -- replicates attach.c logic */
static void
sim_dispatch_input(const struct tkbd_seq *seq)
{
	enum keys_action action;

	if (seq->type == TKBD_MOUSE)
		return;

	/* menu layer */
	if (menu_visible) {
		sim_menu_input(seq);
		return;
	}

	/* prefix key state machine -- synthesize C0 byte from key+modifier */
	uint32_t feed_ch = seq->ch;

	if (feed_ch >= 256 && (seq->mod & TKBD_MOD_CTRL)) {
		if (seq->key >= TKBD_KEY_A && seq->key <= TKBD_KEY_Z)
			feed_ch = seq->key & 0x1F;
		else if (seq->key >= TKBD_KEY_BACKSLASH &&
		    seq->key <= TKBD_KEY_UNDERSCORE)
			feed_ch = seq->key & 0x1F;
		else if (seq->key == TKBD_KEY_AT ||
		    seq->key == TKBD_KEY_SPACE)
			feed_ch = 0x00;
	} else if (feed_ch >= 256) {
		if (seq->key >= TKBD_KEY_A && seq->key <= TKBD_KEY_Z)
			feed_ch = seq->key + 0x20;
		else if (seq->key >= 0x20 && seq->key <= 0x7E)
			feed_ch = seq->key;
	}

	if (feed_ch < 256) {
		action = keys_feed(keybinds, (uint8_t)feed_ch);

		if (action == KEYS_ACTION_CONSUMED)
			return;
		if (action != KEYS_ACTION_NONE) {
			sim_dispatch_action(action);
			return;
		}
	}

	/* forward to PTY */
	forward_count++;
}

/* simulate one read() producing a batch of bytes.
 * after processing, check keys state for deferred menu show
 * (mirrors the main event loop prefix timeout logic). */
static void
sim_read_batch(const char *bytes, int len)
{
	int off = 0;

	while (off < len) {
		struct tkbd_seq seq;
		int consumed;

		memset(&seq, 0, sizeof(seq));
		seq.ch = TKBD_CH_NONE;
		consumed = tkbd_parse(&seq, bytes + off, (size_t)(len - off));
		if (consumed == TKBD_INCOMPLETE)
			break;
		if (consumed == 0) {
			off++;
			continue;
		}
		sim_dispatch_input(&seq);
		off += consumed;
	}

	/* deferred menu show -- mirrors main loop prefix timeout */
	if (keys_get_state(keybinds) == KEYS_STATE_PREFIX)
		sim_menu_show();
}

/* ---- split-read buffering via the real tkbd_drain() ---- */

static char drain_buf[4096];
static int drain_len;

static void
drain_dispatch_cb(void *ctx, const struct tkbd_seq *seq)
{
	(void)ctx;
	sim_dispatch_input(seq);
}

/* Persistent-buffer variant of sim_read_batch that drives the same
 * tkbd_drain() primitive on_stdin_read() uses, so a sequence split across
 * reads is reassembled rather than reparsed from scratch each call. */
static void
sim_read_drain(const char *bytes, int len)
{
	size_t consumed;

	memcpy(drain_buf + drain_len, bytes, (size_t)len);
	drain_len += len;

	consumed = tkbd_drain(drain_buf, (size_t)drain_len, 0,
	    drain_dispatch_cb, NULL);
	if (consumed > 0 && consumed < (size_t)drain_len)
		memmove(drain_buf, drain_buf + consumed,
		    (size_t)drain_len - consumed);
	drain_len -= (int)consumed;
}

/* ---- tests ---- */

static void
test_fast_ctrl_a_space(void)
{
	TEST("Ctrl-A space in one read -> NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01 ", 2);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(menu_show_count == 0, "menu should not appear");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_fast_ctrl_a_n(void)
{
	TEST("Ctrl-A n in one read -> NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01n", 2);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(menu_show_count == 0, "menu should not appear");
	PASS();
}

static void
test_slow_ctrl_a_then_space(void)
{
	TEST("Ctrl-A alone, then space -> menu + NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01", 1);
	ASSERT(menu_visible == 1, "menu should appear");
	ASSERT(menu_show_count == 1, "one menu_show");
	sim_read_batch(" ", 1);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(menu_visible == 0, "menu should be hidden");
	PASS();
}

static void
test_rapid_two_next(void)
{
	TEST("Ctrl-A space Ctrl-A space in one read -> 2x NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01 \x01 ", 4);
	ASSERT(action_count == 2, "expected 2 actions");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "first NEXT_WINDOW");
	ASSERT(action_log[1] == KEYS_ACTION_NEXT_WINDOW, "second NEXT_WINDOW");
	ASSERT(menu_show_count == 0, "no menu flash");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_menu_ctrl_a_then_ctrl_a_space(void)
{
	TEST("menu Ctrl-A: Ctrl-A+space -> LAST_WINDOW, space forwarded");
	reset_state();
	sim_read_batch("\x01", 1);
	ASSERT(menu_visible == 1, "menu should appear from first Ctrl-A");
	ASSERT(menu_show_count == 1, "one menu_show");

	/* second Ctrl-A while the menu is up bounces to the last window and
	 * hides the menu; the following space is then an ordinary keystroke
	 * that reaches the window. */
	sim_read_batch("\x01 ", 2);
	ASSERT(action_count == 1, "expected 1 LAST_WINDOW action");
	ASSERT(action_log[0] == KEYS_ACTION_LAST_WINDOW, "expected LAST_WINDOW");
	ASSERT(menu_visible == 0, "menu hidden after last-window");
	ASSERT(forward_count == 1, "trailing space forwarded to PTY");
	PASS();
}

static void
test_menu_ctrl_a_then_ctrl_a_alone(void)
{
	TEST("menu Ctrl-A: second Ctrl-A alone -> LAST_WINDOW");
	reset_state();
	sim_read_batch("\x01", 1);
	ASSERT(menu_visible == 1, "menu from first Ctrl-A");

	sim_read_batch("\x01", 1);
	ASSERT(action_count == 1, "expected 1 LAST_WINDOW action");
	ASSERT(action_log[0] == KEYS_ACTION_LAST_WINDOW, "expected LAST_WINDOW");
	ASSERT(menu_visible == 0, "menu hidden");
	ASSERT(keys_get_state(keybinds) == KEYS_STATE_NORMAL,
	    "prefix state cleared after last-window");
	ASSERT(forward_count == 0, "action fires, not raw forward");
	PASS();
}

static void
test_menu_a_sends_prefix(void)
{
	TEST("menu Ctrl-A: 'a' -> SEND_PREFIX");
	reset_state();
	sim_read_batch("\x01", 1);
	ASSERT(menu_visible == 1, "menu from Ctrl-A");

	sim_read_batch("a", 1);
	ASSERT(action_count == 1, "expected 1 SEND_PREFIX action");
	ASSERT(action_log[0] == KEYS_ACTION_SEND_PREFIX, "expected SEND_PREFIX");
	ASSERT(menu_visible == 0, "menu hidden");
	ASSERT(forward_count == 0, "prefix goes via action, not raw forward");
	PASS();
}

static void
test_split_rapid_alternating(void)
{
	TEST("alternating single-byte reads: C-a sp C-a sp -> 2x NEXT");
	reset_state();
	sim_read_batch("\x01", 1);	/* menu appears */
	sim_read_batch(" ", 1);		/* NEXT_WINDOW, menu hides */
	ASSERT(action_count == 1, "first NEXT");

	sim_read_batch("\x01", 1);	/* menu appears again */
	sim_read_batch(" ", 1);		/* NEXT_WINDOW, menu hides */
	ASSERT(action_count == 2, "second NEXT");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "first");
	ASSERT(action_log[1] == KEYS_ACTION_NEXT_WINDOW, "second");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_split_ctrl_a_then_space_ctrl_a_space(void)
{
	TEST("Ctrl-A, then sp+C-a+sp -> 2x NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01", 1);
	ASSERT(menu_visible == 1, "menu appears");

	sim_read_batch(" \x01 ", 3);
	ASSERT(action_count == 2, "expected 2 actions");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "first NEXT");
	ASSERT(action_log[1] == KEYS_ACTION_NEXT_WINDOW, "second NEXT");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_literal_prefix_fast(void)
{
	TEST("fast Ctrl-A Ctrl-A -> LAST_WINDOW");
	reset_state();
	sim_read_batch("\x01\x01", 2);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_LAST_WINDOW, "expected LAST_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_menu_command_not_forwarded(void)
{
	TEST("menu command key (space) never forwards raw bytes");
	reset_state();

	/* every byte in a separate read: prefix shows the menu, then the
	 * command key must be consumed as the action, never leaked to PTY. */
	sim_read_batch("\x01", 1);	/* prefix, menu shows */
	sim_read_batch(" ", 1);		/* command key from the menu */

	ASSERT(forward_count == 0, "space must not be forwarded to PTY");
	ASSERT(action_count == 1, "expected 1 NEXT_WINDOW");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	PASS();
}

static void
test_fast_ctrl_a_ctrl_space(void)
{
	TEST("fast Ctrl-A Ctrl-Space -> NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01\x00", 2);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_fast_ctrl_a_ctrl_n(void)
{
	TEST("fast Ctrl-A Ctrl-N -> NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x01\x0E", 2);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_kitty_ctrl_a_space(void)
{
	TEST("kitty CSI 97;5u + space -> NEXT_WINDOW");
	reset_state();
	/* CSI 97;5u = Ctrl-A in kitty keyboard protocol */
	sim_read_batch("\x1b[97;5u ", 8);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_kitty_ctrl_a_ctrl_a(void)
{
	TEST("kitty CSI 97;5u twice -> LAST_WINDOW");
	reset_state();
	sim_read_batch("\x1b[97;5u\x1b[97;5u", 14);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_LAST_WINDOW, "expected LAST_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_kitty_ctrl_a_n(void)
{
	TEST("kitty CSI 97;5u + n -> NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x1b[97;5un", 8);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_mok_ctrl_a_space(void)
{
	TEST("modifyOtherKeys CSI 27;5;97~ + space -> NEXT_WINDOW");
	reset_state();
	/* CSI 27;5;97~ = Ctrl-A in xterm modifyOtherKeys (iTerm2) */
	sim_read_batch("\x1b[27;5;97~ ", 11);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_mok_ctrl_a_ctrl_a(void)
{
	TEST("modifyOtherKeys CSI 27;5;97~ twice -> LAST_WINDOW");
	reset_state();
	sim_read_batch("\x1b[27;5;97~\x1b[27;5;97~", 20);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_LAST_WINDOW, "expected LAST_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_mok_ctrl_a_n(void)
{
	TEST("modifyOtherKeys CSI 27;5;97~ + n -> NEXT_WINDOW");
	reset_state();
	sim_read_batch("\x1b[27;5;97~n", 11);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	ASSERT(forward_count == 0, "no bytes forwarded");
	PASS();
}

static void
test_report_then_mouse_not_merged(void)
{
	TEST("CSI report then SGR mouse: report not merged into mouse");
	reset_state();
	/* a DA2 response (two ';' params, ends in 'c') immediately
	 * followed by a real SGR mouse press. the old whole-buffer scan
	 * for 'm'/'M' merged both into one bogus mouse event, swallowing
	 * the report; each must be handled as its own sequence. */
	sim_read_batch("\x1b[>0;95;0c\x1b[<0;5;5M", 19);
	ASSERT(action_count == 0, "no key action");
	ASSERT(forward_count == 1, "report forwarded as one unknown seq");
	PASS();
}

static void
test_report_then_prefix_survives(void)
{
	TEST("CSI report with 'M' later then Ctrl-A -> NEXT_WINDOW");
	reset_state();
	/* DA2 report, then a real mouse press, then the prefix key: the
	 * prefix must still reach the state machine (the reported iTerm2
	 * symptom was the prefix dying after terminal reports). */
	sim_read_batch("\x1b[>0;95;0c\x1b[<0;5;5M\x01 ", 21);
	ASSERT(action_count == 1, "expected 1 action");
	ASSERT(action_log[0] == KEYS_ACTION_NEXT_WINDOW, "expected NEXT_WINDOW");
	PASS();
}

static void
test_sgr_mouse_still_parses(void)
{
	TEST("SGR mouse ESC[<0;5;5M parses as a mouse event");
	reset_state();
	sim_read_batch("\x1b[<0;5;5M", 8);
	ASSERT(action_count == 0, "no key action for mouse");
	ASSERT(forward_count == 0, "mouse not forwarded as key");
	PASS();
}

static void
test_split_mouse_at_esc_not_shredded(void)
{
	TEST("SGR mouse split at ESC across reads is one event, not shredded");
	reset_state();
	drain_len = 0;
	/* the ESC arrives alone; the report's tail follows in the next read.
	 * it must reassemble into a single mouse event, not a stray ESC key
	 * plus a forwarded "[<0;5;5M" run (macOS Terminal.app chunks input
	 * this way). */
	sim_read_drain("\x1b", 1);
	sim_read_drain("[<0;5;5M", 8);
	ASSERT(forward_count == 0, "split mouse report not forwarded as keys");
	ASSERT(action_count == 0, "no key action from split mouse report");
	ASSERT(drain_len == 0, "no leftover after the full report");
	PASS();
}

static void
test_sgr_mouse_decodes_modifiers(void)
{
	struct tkbd_seq seq;
	int r;

	TEST("SGR mouse decodes shift/alt/ctrl modifier bits");
	/* Alt+left press: button 0 with the meta bit (8) set. */
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[<8;5;5M", 9);
	ASSERT(r == 9, "full SGR report consumed");
	ASSERT(seq.type == TKBD_MOUSE, "parsed as a mouse event");
	ASSERT(seq.key == TKBD_MOUSE_LEFT, "button is left");
	ASSERT((seq.mod & TKBD_MOD_ALT) != 0, "alt modifier set");
	ASSERT((seq.mod & TKBD_MOD_SHIFT) == 0, "shift not set");
	ASSERT((seq.mod & TKBD_MOD_CTRL) == 0, "ctrl not set");

	/* Ctrl+Shift+left drag: button 0 + motion (32) + shift (4) +
	 * ctrl (16) = 52. */
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[<52;5;5M", 10);
	ASSERT(r == 10, "full SGR drag report consumed");
	ASSERT((seq.mod & TKBD_MOD_MOTION) != 0, "motion set");
	ASSERT((seq.mod & TKBD_MOD_SHIFT) != 0, "shift set");
	ASSERT((seq.mod & TKBD_MOD_CTRL) != 0, "ctrl set");
	ASSERT((seq.mod & TKBD_MOD_ALT) == 0, "alt not set");
	PASS();
}

static void
test_incomplete_csi_waits(void)
{
	struct tkbd_seq seq;
	int r;

	TEST("incomplete CSI returns TKBD_INCOMPLETE, not shredded");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	/* ESC [ 1 ; 5 -- a CSI with no final byte yet */
	r = tkbd_parse(&seq, "\x1b[1;5", 5);
	ASSERT(r == TKBD_INCOMPLETE, "expected TKBD_INCOMPLETE");
	PASS();
}

static void
test_kitty_text_char_sets_ch(void)
{
	struct tkbd_seq seq;
	int r;

	/* A window that enabled the kitty keyboard protocol leaves the outer
	 * terminal reporting letters as "CSI code;mods u" instead of raw
	 * bytes.  seq.ch must still carry the typed character, honoring shift,
	 * so the command line and pickers echo it. */
	TEST("kitty CSI 98u decodes to 'b'");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[98u", 5);
	ASSERT(r == 5, "sequence consumed");
	ASSERT(seq.ch == 'b', "ch is lowercase b");
	ASSERT((seq.mod & TKBD_MOD_SHIFT) == 0, "no shift");

	TEST("kitty CSI 98;2u decodes to 'B'");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[98;2u", 7);
	ASSERT(r == 7, "sequence consumed");
	ASSERT(seq.ch == 'B', "shift uppercases ch");
	ASSERT((seq.mod & TKBD_MOD_SHIFT) != 0, "shift set");

	TEST("kitty CSI 32u decodes to space");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[32u", 5);
	ASSERT(r == 5, "sequence consumed");
	ASSERT(seq.ch == ' ', "ch is a space");

	/* Ctrl combos stay a control key: ch must remain unset so the prefix
	 * machine synthesizes the C0 byte from key+mod. */
	TEST("kitty CSI 97;5u (Ctrl-A) leaves ch unset");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[97;5u", 7);
	ASSERT(r == 7, "sequence consumed");
	ASSERT(seq.ch == TKBD_CH_NONE, "ctrl keeps ch unset");
	ASSERT((seq.mod & TKBD_MOD_CTRL) != 0, "ctrl set");

	TEST("modifyOtherKeys CSI 27;2;66~ decodes to 'B'");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b[27;2;66~", 10);
	ASSERT(r == 10, "sequence consumed");
	ASSERT(seq.ch == 'B', "shift uppercases ch");
	PASS();
}

static void
test_lone_esc_is_esc_key(void)
{
	struct tkbd_seq seq;
	int r;

	TEST("lone ESC parses as ESC key, not incomplete");
	memset(&seq, 0, sizeof(seq));
	seq.ch = TKBD_CH_NONE;
	r = tkbd_parse(&seq, "\x1b", 1);
	ASSERT(r == 1, "ESC consumed as 1 byte");
	ASSERT(seq.key == TKBD_KEY_ESC, "expected ESC key");
	PASS();
}

int
main(void)
{
	keybinds = keys_new(0x01); /* Ctrl-A prefix */
	if (!keybinds) {
		fprintf(stderr, "keys_new failed\n");
		return 1;
	}

	printf("attach input dispatch tests:\n");
	test_fast_ctrl_a_space();
	test_fast_ctrl_a_n();
	test_slow_ctrl_a_then_space();
	test_rapid_two_next();
	test_menu_ctrl_a_then_ctrl_a_space();
	test_menu_ctrl_a_then_ctrl_a_alone();
	test_menu_a_sends_prefix();
	test_split_rapid_alternating();
	test_split_ctrl_a_then_space_ctrl_a_space();
	test_literal_prefix_fast();
	test_menu_command_not_forwarded();
	test_fast_ctrl_a_ctrl_space();
	test_fast_ctrl_a_ctrl_n();
	test_kitty_ctrl_a_space();
	test_kitty_ctrl_a_ctrl_a();
	test_kitty_ctrl_a_n();
	test_mok_ctrl_a_space();
	test_mok_ctrl_a_ctrl_a();
	test_mok_ctrl_a_n();
	test_report_then_mouse_not_merged();
	test_report_then_prefix_survives();
	test_sgr_mouse_still_parses();
	test_sgr_mouse_decodes_modifiers();
	test_split_mouse_at_esc_not_shredded();
	test_incomplete_csi_waits();
	test_kitty_text_char_sets_ch();
	test_lone_esc_is_esc_key();

	keys_free(keybinds);

	printf("\n%d tests, %d failures\n", test_count, fail_count);
	return fail_count > 0 ? 1 : 0;
}
