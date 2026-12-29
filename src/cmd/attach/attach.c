/* attach.c : connect to server and relay terminal I/O */
/* Copyright (c) 2026 Jon Mayo
 * Licensed under MIT-0 OR PUBLIC DOMAIN */

#include "attach_ui.h"
#include "multicall.h"
#include "lu_umask.h"
#include "prefix_menu.h"
#include "picker.h"
#include "session_picker.h"
#include "share_menu.h"
#include "apps_menu.h"
#include "color_picker.h"
#include "selection.h"
#include "theme_cfg.h"
#include "gpm_mouse.h"

#include "iox_loop.h"
#include "iox_fd.h"
#include "iox_signal.h"
#include "iox_timer.h"
#include "ipc.h"
#include "ipc_msg.h"
#include "ipc_transport.h"
#include "ipc_transport_netchan.h"
#include "keystore.h"
#include "nc_crypto.h"
#include "nc_auth.h"
#include "nc_udp.h"
#include "lumi_msg.h"
#include "proxy_msg.h"
#include "byte_order.h"
#include "sessdir.h"
#include "sessdir_layout.h"
#include "sessdir_state.h"
#include "sessdir_control.h"
#include "sessdir_watch.h"
#include "tio.h"
#include "tio_write.h"
#include "vt_parse.h"
#include "vt_ops.h"
#include "render.h"
#include "rune_width.h"
#include "utf8.h"
#include "tui_term.h"
#include "predict.h"
#include "cfg.h"
#include "log.h"
#include "dbg.h"
#include "tkbd.h"
#include "wm.h"
#include "tile.h"
#include "str.h"
#include "xmalloc.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <time.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <termios.h>
#include <sys/wait.h>
#include <unistd.h>

static struct render *renderer;
#define CLIENT_WIN_MAX 32

static uint32_t watched_id;	/* window we're subscribed to */
static int watching;		/* nonzero if subscribed */

/* ---- micro-server connection table ---- */

struct mconn {
	int		fd;		/* raw fd, kept for the event loop */
	struct ipc_transport *t;	/* carries messages; NULL when remote */
	pid_t		pid;		/* = window ID */
	int		num;		/* stable window number, -1 if unknown */
	char		title[128];
	char		deftitle[128];	/* name to show when the program has
					 * set no title of its own */
};

static struct mconn mconns[CLIENT_WIN_MAX];
static int mconn_count;

/* report the hosting terminal's colors to one window's mserver; see
 * term_fg below for why the client keeps them */
static void term_colors_send(struct mconn *mc);

static int sessdir_watch_fd = -1;
int sessdir_watch_degraded;	/* nonzero: sessdir watch unavailable, so
				 * new windows are not auto-discovered live */
static char *session_name;	/* set in main for micro mode (allocated) */

/* ---- remote proxy state ---- */

static int is_remote;
static int rproxy_fd = -1;
static pid_t rproxy_pid;

/* netchan remote carrier: an alternative to the SSH pipe (rproxy_fd).
 * when remote_netchan is set, the proxy envelope rides an ipc_transport
 * (rnet) over UDP instead of proxy_msg over a raw fd, and a re-armed
 * one-shot timer services netchan while the link is idle. */
static struct ipc_transport *rnet;
static int remote_netchan;
static int net_service_timer = -1;
static int net_registered_fd = -1;	/* rnet's fd currently in the iox loop */
static uint32_t net_last_roam_ms;	/* rate-limit automatic roams */
#define NET_SERVICE_MS	100
#define NET_ROAM_COOLDOWN_MS	1000

/* Returns 1 if name is remote (scp-style), 0 if local.
 * On remote: *user may be NULL, *host and *rsession are set.
 * Pointers into the original string -- caller must not free them. */
static int
parse_session_name(const char *name, const char **user,
    const char **host, const char **rsession)
{
	const char *colon, *at;

	*user = NULL;
	*host = NULL;
	*rsession = NULL;

	/* leading / or . -> local path, not remote */
	if (name[0] == '/' || name[0] == '.')
		return 0;

	colon = strchr(name, ':');
	if (!colon)
		return 0;

	at = strchr(name, '@');
	if (at && at < colon) {
		/* user@host:session */
		static char ubuf[128], hbuf[256];
		size_t ulen = (size_t)(at - name);
		size_t hlen = (size_t)(colon - at - 1);

		if (ulen >= sizeof(ubuf) || hlen >= sizeof(hbuf))
			return 0;
		memcpy(ubuf, name, ulen);
		ubuf[ulen] = '\0';
		memcpy(hbuf, at + 1, hlen);
		hbuf[hlen] = '\0';
		*user = ubuf;
		*host = hbuf;
	} else {
		/* host:session */
		static char hbuf[256];
		size_t hlen = (size_t)(colon - name);

		if (hlen >= sizeof(hbuf))
			return 0;
		memcpy(hbuf, name, hlen);
		hbuf[hlen] = '\0';
		*host = hbuf;
	}

	*rsession = colon[1] ? colon + 1 : "0";
	return 1;
}

/* ---- tiled mode state ---- */

static struct tile *tilemgr;		/* NULL when not tiled */
static struct wm *wmgr;			/* turbo layout, NULL when not turbo */
static int tile_need_full;		/* next render should be full redraw */
static int resize_mode;			/* 1 = hjkl resize mode active */
static int altscreen_scrollback;	/* capture alt-screen into scrollback */
static int mouse_alt_passthru;		/* Alt+mouse forwards to the app */
static int scrollback_mode;		/* 1 = viewing scrollback buffer */
static int scrollback_offset;		/* lines scrolled back (0 = live) */
static uint32_t scrollback_win_id;	/* window we entered scrollback on */
static struct taskbar *scrollback_sb;	/* taskbar for scrollback mode */

/* ---- keyboard copy mode (within scrollback) ---- */
static int copy_cur_row, copy_cur_col;	/* copy cursor, screen coords */
static int copy_anchor_row, copy_anchor_col; /* selection mark, screen coords */
static int copy_selecting;		/* 1 = mark set, extending selection */
static enum sel_mode copy_gran;		/* char/line/block granularity */

/* ---- command input line (Ctrl-A :) ---- */
static int cmdline_visible;		/* 1 = command line prompt active */
static char cmd_buf[512];		/* current input text */
static size_t cmd_len;			/* bytes in cmd_buf */
static char cmd_msg[128];		/* transient result/error message */
static int cmdline_row(void);
static void cmdline_render(void);
static void paste_cancel(void);

/* ---- transient notice line ----
 *
 * A short message shown on the taskbar row for a few seconds: why a
 * keystroke was refused, and from step 9 who joined or left. It takes no
 * keyboard, unlike the command line it shares a row with.
 */
static char notice_msg[128];
static void notice_show(const char *msg);
static void notice_render(void);
static void client_roster_update(void);
static void share_marker_update(void);
static int view_clipped(void);
static void role_announce(void);
static int share_resize_negotiate;	/* viewers vote on the window size */
static void mirror_publish(void);
static void mirror_sync(void);
static int mirror_following(void);
static int layout_dirty;	/* our layout changed since it was published */

/* the event loop, for the notice's expiry timer.  set once the loop
 * exists; a notice raised before that simply has no timer to clear it. */
static struct iox_loop *ui_loop;

/* ---- shared attach role ----
 *
 * What the servers granted us, not what we asked for. A view-only client
 * receives output and drives its own local UI, and sends nothing that
 * would change the session.
 */
static uint8_t client_role = IPC_ROLE_WRITE;
static uint8_t client_attach_flags;	/* what we ask each server for */

/* -x: attach alongside whoever is already there instead of displacing
 * them. Without it an attach takes the session over, which is what a
 * person reattaching to their own work almost always means. */
static int share_join;

/* Writers currently in the roster, kept in step with share_marker_update()
 * rather than rescanned per keystroke. Defaults to 1 ("just me") whenever
 * the roster is not something this process can see, so prediction stays on
 * unless it is positively known there is more than one writer -- see
 * predict_key's call site (13-e). */
static int share_writer_count = 1;

static int need_render;			/* screen needs repaint before poll */
static int need_taskbar;			/* taskbar needs redraw */

/* ---- mouse selection state ---- */

static int sel_pending;			/* left press, waiting for drag */
static int sel_press_row, sel_press_col;
static uint32_t sel_press_id;
static struct tkbd_seq sel_press_seq;	/* saved press for click-through */

/* double/triple click tracking */
static int sel_click_count;
static int sel_click_row, sel_click_col;
static uint32_t sel_click_id;
static int sel_dblclick_timer_id = -1;

static struct mconn *
mconn_find_by_fd(int fd)
{
	int i;

	for (i = 0; i < mconn_count; i++) {
		if (mconns[i].fd == fd)
			return &mconns[i];
	}
	return NULL;
}

static struct mconn *
mconn_find_by_pid(pid_t pid)
{
	int i;

	for (i = 0; i < mconn_count; i++) {
		if (mconns[i].pid == pid)
			return &mconns[i];
	}
	return NULL;
}

/* forward declarations for micro-server callbacks */
static void on_mserver_read(struct iox_loop *lp, int fd,
    unsigned events, void *arg);
static int turbo_focused_id(uint32_t *out_id);
static int mconn_ipc_send(struct mconn *mc, uint32_t type,
    const void *payload, uint32_t len);
static int mconn_ipc_send_empty(struct mconn *mc, uint32_t type);
static int mconn_ipc_send_size(struct mconn *mc, uint32_t type,
    int rows, int cols);

static struct mconn *
mconn_add(struct iox_loop *lp, pid_t pid, int fd, const char *title)
{
	struct mconn *mc;

	if (mconn_count >= CLIENT_WIN_MAX)
		return NULL;
	mc = &mconns[mconn_count++];
	mc->fd = fd;
	/* wrap the connected fd in a transport for message I/O.  remote
	 * windows carry fd = -1 (multiplexed over the proxy) and have no
	 * per-window transport. */
	mc->t = (fd >= 0) ? ipc_transport_unix_new(fd) : NULL;
	mc->pid = pid;
	mc->num = -1;
	if (title) {
		size_t len = utf8_trunc(title, sizeof(mc->title));
		memcpy(mc->title, title, len);
		mc->title[len] = '\0';
	} else {
		mc->title[0] = '\0';
	}
	/* the session directory's name for this window (the command it
	 * runs, until the program sets a title) is the fallback whenever
	 * the window's VT carries no title of its own */
	memcpy(mc->deftitle, mc->title, strlen(mc->title) + 1);
	if (lp)
		iox_fd_add(lp, fd, IOX_READ, on_mserver_read, mc);
	term_colors_send(mc);
	return mc;
}

static void
mconn_remove(struct iox_loop *lp, pid_t pid)
{
	int i;

	for (i = 0; i < mconn_count; i++) {
		if (mconns[i].pid == pid) {
			if (mconns[i].fd >= 0 && lp)
				iox_fd_remove(lp, mconns[i].fd);
			ipc_transport_free(mconns[i].t);	/* closes fd */
			mconns[i].t = NULL;
			mconns[i] = mconns[--mconn_count];
			return;
		}
	}
}

static void
mconn_disconnect_all(struct iox_loop *lp)
{
	int i;

	for (i = 0; i < mconn_count; i++) {
		mconn_ipc_send_empty(&mconns[i], IPC_MSG_DETACH);
		if (mconns[i].fd >= 0 && lp)
			iox_fd_remove(lp, mconns[i].fd);
		ipc_transport_free(mconns[i].t);	/* closes fd */
		mconns[i].t = NULL;
	}
	mconn_count = 0;
}

/* get the focused/active mserver connection.
 * returns NULL if no connection is active. */
static struct mconn *
mconn_focused(void)
{
	uint32_t id;
	struct mconn *mc;

	if (client_mode == CLIENT_MODE_TURBO) {
		if (turbo_focused_id(&id)) {
			mc = mconn_find_by_pid((pid_t)id);
			if (mc)
				return mc;
		}
	}

	if (tilemgr) {
		id = tile_focused_id(tilemgr);
		if (id)
			return mconn_find_by_pid((pid_t)id);
		return NULL;	/* tiled: no fallback to watched_id */
	}

	/* screen mode fallback via watched_id */
	if (watching)
		return mconn_find_by_pid((pid_t)watched_id);
	return NULL;
}

/* get the transport for the focused/active mserver connection.
 * returns NULL if no connection is active (or the session is remote). */
struct ipc_transport *
mconn_focused_transport(void)
{
	struct mconn *mc = mconn_focused();

	return mc ? mc->t : NULL;
}

/* messages that change a window rather than observe it */
static int
msg_mutates(uint32_t type)
{
	switch (type) {
	case IPC_MSG_INPUT:
	case IPC_MSG_INPUT_BEGIN:
	case IPC_MSG_INPUT_END:
	case IPC_MSG_KILL:
	case IPC_MSG_FLOW_CTRL:
	case IPC_MSG_ATTR_SET:
	case IPC_MSG_ATTR_DELETE:
	case IPC_MSG_ATTR_TXN_COMMIT:
	case IPC_MSG_TERM_COLORS:
		return 1;
	}
	return 0;
}

/* send IPC message to a specific mserver, routing through proxy
 * envelope when connected to a remote session.
 *
 * Read-only is enforced here rather than at each call site.  Every
 * client-to-server message in this file goes through this function, so a
 * call site added later cannot forget the check, and the servers refuse
 * these messages anyway: this only spares the user a round trip and an
 * error for something we already know is not allowed. */
static int
mconn_ipc_send(struct mconn *mc, uint32_t type,
    const void *payload, uint32_t len)
{
	/* A client that opted out of sizing does not tell servers how big
	 * it is: its terminal is nobody else's business, and it crops what
	 * does not fit. */
	if (type == IPC_MSG_WIN_RESIZE &&
	    (client_attach_flags & IPC_ATTACH_F_SIZE_OBSERVE))
		return -1;

	if (client_role != IPC_ROLE_WRITE && msg_mutates(type)) {
		/* a deliberate act by the user is worth a word, and the word
		 * names the act: killing a window is not typing, so "another
		 * client has the keyboard" would misread as a non-sequitur.
		 * a resize or a flow-control nudge is ours, and saying
		 * anything about those would be noise. */
		if (type == IPC_MSG_KILL)
			notice_show("read-only: cannot close a window");
		else if (type == IPC_MSG_INPUT)
			notice_show("read-only: another client has the keyboard");
		return -1;
	}
	if (is_remote) {
		if (remote_netchan)
			return proxy_msg_xsend(rnet, (uint32_t)mc->pid,
			    type, payload, len);
		return proxy_msg_send(rproxy_fd, (uint32_t)mc->pid,
		    type, payload, len);
	}
	if (!mc->t)
		return -1;
	return ipc_transport_send(mc->t, type, payload, len);
}

static int
mconn_ipc_send_empty(struct mconn *mc, uint32_t type)
{
	return mconn_ipc_send(mc, type, NULL, 0);
}

static void outer_cell_px(int *pw, int *ph);

static int
mconn_ipc_send_size(struct mconn *mc, uint32_t type, int rows, int cols)
{
	struct ipc_size sz;
	uint8_t buf[24];
	int n, cpw, cph;

	sz.rows = (uint16_t)rows;
	sz.cols = (uint16_t)cols;
	/* include the outer terminal's cell pixel size so the server can set
	 * the pty pixel dimensions and do graphics cursor accounting */
	outer_cell_px(&cpw, &cph);
	sz.cell_pw = (uint16_t)cpw;
	sz.cell_ph = (uint16_t)cph;
	n = ipc_size_encode(&sz, buf, sizeof(buf));
	if (n < 0)
		return -1;
	return mconn_ipc_send(mc, type, buf, (uint32_t)n);
}

/* send WIN_RESIZE to all connected mservers */
static void
micro_resize_all(int rows, int cols)
{
	int i;

	for (i = 0; i < mconn_count; i++)
		mconn_ipc_send_size(&mconns[i], IPC_MSG_WIN_RESIZE,
		    rows, cols);
}

/* ask every connected mserver to re-send its screen replay.  used after
 * the panes have been sized so each window resyncs at its final size,
 * without relying on the child process to repaint after SIGWINCH (a
 * full-screen alt-screen app that does not redraw would otherwise leave
 * the pane blank until the next unrelated update). */
static void
mconn_request_refresh_all(void)
{
	int i;

	for (i = 0; i < mconn_count; i++)
		mconn_ipc_send_empty(&mconns[i], IPC_MSG_REFRESH);
}

static int mconn_refresh(struct iox_loop *lp);

/* A new mserver registers its session directory slightly before it begins
 * listening, so an immediate rescan can miss it. Retry a few times with a
 * short delay to win that race. This makes new windows appear even when the
 * sessdir watch is unavailable (e.g. inotify instances exhausted). */
#define SPAWN_RESCAN_TRIES	5
#define SPAWN_RESCAN_DELAY_MS	80

struct spawn_rescan {
	int tries_left;
};

static void
spawn_rescan_cb(struct iox_loop *lp, void *arg)
{
	struct spawn_rescan *sr = arg;

	/* mconn_refresh() is idempotent: already-connected windows are
	 * skipped, so racing with the watch (when it works) is harmless. */
	if (mconn_refresh(lp) <= 0 && --sr->tries_left > 0) {
		if (iox_timer_add(lp, SPAWN_RESCAN_DELAY_MS,
		    spawn_rescan_cb, sr) >= 0)
			return;
	}
	free(sr);
}

/* spawn a new mserver for this session */
static void
micro_spawn_window(struct iox_loop *lp, const char *name)
{
	pid_t pid;
	struct spawn_rescan *sr;

	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		char *child_argv[] = {
		    "lumi-mserver", "-s", (char *)name, NULL,
		};

		/* the token's descriptor is close-on-exec, but this child
		 * runs the server in-process when no lumi-mserver binary is
		 * found, and an mserver holding the session's keyboard lock
		 * would keep it long after we detached */
		sessdir_token_forget();
		_exit(multicall_exec_cmd("mserver", 3, child_argv));
	}

	/* parent: the watch picks this up if it is working; also schedule
	 * active rescans so the window still appears when it is not. */
	if (lp && (sr = malloc(sizeof(*sr))) != NULL) {
		sr->tries_left = SPAWN_RESCAN_TRIES;
		if (iox_timer_add(lp, SPAWN_RESCAN_DELAY_MS,
		    spawn_rescan_cb, sr) < 0)
			free(sr);
	}
}

const char *
micro_current_session(void)
{
	return session_name;
}

/* forward declarations for functions defined after turbo section */
static void mconn_sync_winlist(void);
static void micro_cycle_focus(int dir);
static void remove_window(struct iox_loop *lp, uint32_t pid);

/* ---- per-window VT state ---- */

#define SCROLLBACK_LINES 2000

/* per-window layout snapshot: which arrangement algorithm placed this
 * window and where.  used to decide whether a compositor should recapture
 * the window (layout.mode != active mode) or restore it in place. */
struct win_layout {
	enum client_mode mode;
	int		x, y, w, h;
	int		valid;		/* nonzero if populated */
};

/* A kitty graphics command as a window's store keeps it: the raw APC bytes
 * to emit, and for a display command the window cell to emit them at.  The
 * store holds every command of an image in arrival order, grouped by the
 * image it belongs to (grp): the transmit and all its chunks, the frames
 * and animation control that build on it, and its placements, so a replay
 * rebuilds the image on the host as the program did, animation included.
 * Eviction drops whole groups, oldest first, by byte count. */
struct kgfx_img {
	char	*raw;		/* full "\e <intro> ... \e\\" bytes */
	size_t	 len;
	int	 row, col;	/* window cell of the image top-left */
	uint32_t num;		/* the command's image number (I=), 0 none */
	uint32_t id;		/* the host-assigned image id, once its reply
				 * resolved num; or the command's own i= */
	uint32_t plc;		/* placement id (p=), 0 none */
	uint32_t grp;		/* the image this command belongs to */
	uint32_t win;		/* the window it belongs to */
	int	 action;	/* the command's a= letter, 0 none */
	unsigned placed:1;	/* a display command (a=T or a=p): anchored */
	unsigned hidden:1;	/* its placement was deleted; replay as data */
	unsigned sent:1;	/* written to the host at least once */
	unsigned once:1;	/* a query or delete: send once, then forget */
	unsigned lost:1;	/* the host reported its image gone: the next
				 * emission sends the data again */
};

/* bytes of commands one window keeps for replay; the newest image may push
 * the store past this, older ones are evicted to make room */
#define KGFX_STORE_BYTES_MAX	(16u << 20)

struct client_window {
	uint32_t	id;
	struct vt_state	*vt;
	struct vt_parse	*parser;
	struct predict	*pred;
	int		keep_open;	/* -1=default, 0=no, 1=yes */
	int		dead;		/* child process has exited */
	int		scroll_lock;	/* output frozen */
	int		input_lock;	/* keystrokes discarded */
	int		mouse_passthru;	/* forward all mouse events to the app */
	struct win_layout layout;	/* current mode's placement */
	struct win_layout prev_layout;	/* saved from previous mode */
	char		title_override[128];	/* :title override, "" = none */
	struct kgfx_img	*gfx;		/* recorded graphics, for replay */
	int		gfx_n, gfx_cap;
	size_t		gfx_bytes;	/* raw bytes held in gfx */
	uint32_t	gfx_grp_next;	/* last image group number handed out */
	uint32_t	gfx_open_grp;	/* image whose chunked transmit is open */
};

static struct client_window cwins[CLIENT_WIN_MAX];
static int cwin_count;
static int keep_open_default;		/* global: keep window after child exits */

/* resolve per-window keep_open tri-state against global default */
static int
cwin_should_keep_open(const struct client_window *cw)
{
	if (cw->keep_open >= 0)
		return cw->keep_open;
	return keep_open_default;
}

/* effective on-screen title for a window: a :title override wins over
 * the live VT title, which the running program can change at any time.
 * cw may be NULL (a window we have not materialized locally). */
static const char *
cwin_effective_title(const struct client_window *cw, const char *vt_title)
{
	if (cw && cw->title_override[0])
		return cw->title_override;
	return vt_title;
}

/*
 * Most-recently-used window order.  mru[0] is the current window, mru[1]
 * the one focused before it, and so on.  The list is refreshed once per
 * event-loop iteration from the live focus (mru_note_focus), so every
 * focus path updates it without each having to call in.  It drives the
 * last-window bounce (Ctrl-A Ctrl-A) and the focus fallback when the
 * current window closes.
 */
static uint32_t mru[CLIENT_WIN_MAX];
static int mru_len;

/* move id to the front of the MRU list, inserting it if absent */
static void
mru_touch(uint32_t id)
{
	int i, n;

	if (id == 0 || (mru_len > 0 && mru[0] == id))
		return;
	for (i = 0, n = 0; i < mru_len; i++) {
		if (mru[i] != id)
			mru[n++] = mru[i];
	}
	if (n > CLIENT_WIN_MAX - 1)
		n = CLIENT_WIN_MAX - 1;
	memmove(&mru[1], &mru[0], (size_t)n * sizeof(mru[0]));
	mru[0] = id;
	mru_len = n + 1;
}

/* drop id from the MRU list */
static void
mru_remove(uint32_t id)
{
	int i, n;

	for (i = 0, n = 0; i < mru_len; i++) {
		if (mru[i] != id)
			mru[n++] = mru[i];
	}
	mru_len = n;
}

/* the window focused before the current one, or 0 if there is none */
static uint32_t
mru_prev(void)
{
	return mru_len >= 2 ? mru[1] : 0;
}

/* most-recently-used window that still has a live connection, or 0 */
static uint32_t
mru_recent_live(void)
{
	int i;

	for (i = 0; i < mru_len; i++) {
		if (mconn_find_by_pid((pid_t)mru[i]))
			return mru[i];
	}
	return 0;
}

/* record the live focus at the front of the MRU list */
static void
mru_note_focus(void)
{
	if (watching && watched_id != 0)
		mru_touch(watched_id);
}

static struct client_window *
cwin_find(uint32_t id)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		if (cwins[i].id == id)
			return &cwins[i];
	}
	return NULL;
}

/* return the focused client_window, or NULL */
static struct client_window *
cwin_focused(void)
{
	uint32_t id;

	if (client_mode == CLIENT_MODE_TURBO) {
		if (turbo_focused_id(&id))
			return cwin_find(id);
	}

	if (tilemgr) {
		id = tile_focused_id(tilemgr);
		if (id)
			return cwin_find(id);
		return NULL;
	}
	if (watching)
		return cwin_find(watched_id);
	return NULL;
}

/* The outer terminal's cell pixel size as it answered CSI 16 t (cell size)
 * or CSI 14 t (text area size), for terminals whose winsize carries no
 * pixel dimensions.  term_cell_src is the report it came from, 6 or 4, or
 * 0 while unknown; a text-area report never overrides a cell-size one. */
static int term_cell_pw, term_cell_ph, term_cell_src;

/* cell pixel size of the outer terminal, from its winsize or, failing
 * that, from its answer to the cell-size query; each out param is 0 when
 * neither knows */
static void
outer_cell_px(int *pw, int *ph)
{
	struct winsize ws;

	*pw = 0;
	*ph = 0;
	if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 &&
	    ws.ws_row > 0 && ws.ws_col > 0) {
		*pw = ws.ws_xpixel / ws.ws_col;
		*ph = ws.ws_ypixel / ws.ws_row;
	}
	if (*pw == 0 || *ph == 0) {
		*pw = term_cell_pw;
		*ph = term_cell_ph;
	}
}

/* Graphics images recorded during a parse, to be emitted at render time.
 * Writing an image to the outer terminal mid-parse (as this callback used
 * to) lands it at whatever position the previous render left the outer
 * cursor, because rendering is deferred.  Recording the image with its cell
 * position and emitting it after the renderer has drawn and positioned the
 * cells anchors it to the content. */
/* The keys of a kitty graphics command's control section that matter for
 * reply routing: its action, image id (i=), image number (I=), and quiet
 * level (q=: 0 all replies, 1 errors only, 2 none).  ctl_len is the length
 * of the control section after the leading 'G', up to the ';' or the end. */
struct kgfx_ctl {
	int		action;
	uint32_t	img;
	uint32_t	num;
	int		quiet;
	int		s, v;		/* image pixel width/height, 0 unknown */
	int		x, y, w, h;	/* source rectangle in pixels, 0 unset */
	int		c, r;		/* display cells, 0 unset */
	uint32_t	plc;		/* placement id (p=), 0 unset */
	int		more;		/* m=1: more chunks follow */
	int		del;		/* d= target letter, 0 unset */
	size_t		ctl_len;
};

static void
kgfx_ctl_parse(const char *data, size_t len, struct kgfx_ctl *c)
{
	const char *p, *end;

	memset(c, 0, sizeof(*c));
	if (len < 1 || data[0] != 'G')
		return;
	p = data + 1;
	end = p;
	while (end < data + len && *end != ';')
		end++;
	c->ctl_len = (size_t)(end - p);

	while (p < end) {
		int key = *p++;
		int vch;
		unsigned long val = 0;

		if (p < end && *p == '=')
			p++;
		vch = (p < end && *p != ',') ? (unsigned char)*p : 0;
		while (p < end && *p >= '0' && *p <= '9')
			val = val * 10 + (unsigned long)(*p++ - '0');
		switch (key) {
		case 'a': c->action = vch;		break;
		case 'i': c->img = (uint32_t)val;	break;
		case 'I': c->num = (uint32_t)val;	break;
		case 'q': c->quiet = (int)val;		break;
		case 's': c->s = (int)val;			break;
		case 'v': c->v = (int)val;			break;
		case 'x': c->x = (int)val;			break;
		case 'y': c->y = (int)val;			break;
		case 'w': c->w = (int)val;			break;
		case 'h': c->h = (int)val;			break;
		case 'c': c->c = (int)val;			break;
		case 'r': c->r = (int)val;			break;
		case 'p': c->plc = (uint32_t)val;	break;
		case 'm': c->more = (int)val;		break;
		case 'd': c->del = vch;			break;
		}
		while (p < end && *p != ',')
			p++;
		if (p < end && *p == ',')
			p++;
	}
}

/* Graphics commands forwarded to the outer terminal that still await its
 * reply, oldest first.  The reply names the image by number (I=) when the
 * command did, or by id (i=), and is routed back to the window that sent
 * the command; a reply that names neither answers the oldest.  Only the
 * visible window forwards, so numbers cannot collide across windows here.
 * A window that closes takes its entries with it. */
#define KGFX_PEND_MAX 64
struct kgfx_pending {
	uint32_t win, num, img;
};
static struct kgfx_pending kgfx_pend[KGFX_PEND_MAX];
static int kgfx_pend_n;

static void
kgfx_pend_push(uint32_t win, uint32_t num, uint32_t img)
{
	if (kgfx_pend_n >= KGFX_PEND_MAX) {
		memmove(kgfx_pend, kgfx_pend + 1,
		    (KGFX_PEND_MAX - 1) * sizeof(kgfx_pend[0]));
		kgfx_pend_n = KGFX_PEND_MAX - 1;
	}
	kgfx_pend[kgfx_pend_n].win = win;
	kgfx_pend[kgfx_pend_n].num = num;
	kgfx_pend[kgfx_pend_n].img = img;
	kgfx_pend_n++;
}

/* remove entry i and return its window */
static uint32_t
kgfx_pend_pop(int i)
{
	uint32_t win = kgfx_pend[i].win;

	memmove(kgfx_pend + i, kgfx_pend + i + 1,
	    (size_t)(kgfx_pend_n - i - 1) * sizeof(kgfx_pend[0]));
	kgfx_pend_n--;
	return win;
}

/* the window a reply naming num and/or img belongs to, taking the entry;
 * 0 when nothing is waiting */
static uint32_t
kgfx_pend_take(uint32_t num, uint32_t img)
{
	int i;

	if (kgfx_pend_n == 0)
		return 0;
	for (i = 0; i < kgfx_pend_n; i++) {
		if ((num && kgfx_pend[i].num == num) ||
		    (!num && img && kgfx_pend[i].img == img))
			return kgfx_pend_pop(i);
	}
	if (num || img)
		return 0;		/* named, but nothing matches */
	return kgfx_pend_pop(0);
}

static void
kgfx_pend_drop_win(uint32_t win)
{
	int i = 0;

	while (i < kgfx_pend_n) {
		if (kgfx_pend[i].win == win)
			kgfx_pend_pop(i);
		else
			i++;
	}
}

/* Lazy replay: on a redraw an image the host already holds is only placed
 * again, by id, instead of being transmitted again.  The placement goes
 * out with q=1, so the host answers only if it has dropped the image, and
 * that answer is the client's business, not the program's: entries here
 * are what such a reply may be answering.  A host that keeps the image
 * says nothing, so entries lapse after a short while.  A reply marks the
 * image lost and the next flush transmits it again. */
struct kgfx_lazy {
	uint32_t win;
	uint32_t img;
	time_t at;
};
#define KGFX_LAZY_MAX 64
#define KGFX_LAZY_WAIT_SEC 3
static struct kgfx_lazy kgfx_lazy[KGFX_LAZY_MAX];
static int kgfx_lazy_n;

/* attach.graphics-replay: lazy (default) re-places images the host holds,
 * full transmits every image again */
static int gfx_replay_lazy = 1;

static void
kgfx_lazy_pop(int i)
{
	memmove(kgfx_lazy + i, kgfx_lazy + i + 1,
	    (size_t)(kgfx_lazy_n - i - 1) * sizeof(kgfx_lazy[0]));
	kgfx_lazy_n--;
}

/* forget re-placements old enough that the host would have complained */
static void
kgfx_lazy_expire(void)
{
	time_t now = time(NULL);

	while (kgfx_lazy_n > 0 && now - kgfx_lazy[0].at > KGFX_LAZY_WAIT_SEC)
		kgfx_lazy_pop(0);
}

static void
kgfx_lazy_push(uint32_t win, uint32_t img)
{
	kgfx_lazy_expire();
	if (kgfx_lazy_n >= KGFX_LAZY_MAX)
		kgfx_lazy_pop(0);
	kgfx_lazy[kgfx_lazy_n].win = win;
	kgfx_lazy[kgfx_lazy_n].img = img;
	kgfx_lazy[kgfx_lazy_n].at = time(NULL);
	kgfx_lazy_n++;
}

/* the window whose re-placement of image img is waiting, taking the entry;
 * 0 when none is */
static uint32_t
kgfx_lazy_take(uint32_t img)
{
	int i;

	kgfx_lazy_expire();
	for (i = 0; i < kgfx_lazy_n; i++) {
		if (kgfx_lazy[i].img == img) {
			uint32_t win = kgfx_lazy[i].win;

			kgfx_lazy_pop(i);
			return win;
		}
	}
	return 0;
}

/* a re-placement went out recently enough that the host may still answer */
static int
kgfx_lazy_expected(void)
{
	kgfx_lazy_expire();
	return kgfx_lazy_n > 0;
}

static void
kgfx_lazy_drop_win(uint32_t win)
{
	int i = 0;

	while (i < kgfx_lazy_n) {
		if (kgfx_lazy[i].win == win)
			kgfx_lazy_pop(i);
		else
			i++;
	}
}

/* Write a stored kitty command with some control keys replaced: every key
 * whose letter is in drop is left out, and add (comma-separated key=value
 * text, or "") goes on the end of the control section.  The payload after
 * the ';' is written untouched, or left out when payload is 0. */
static void
kgfx_write_edited(const char *raw, size_t len, const char *drop,
    const char *add, int payload)
{
	const char *ctl = raw + 3;		/* after ESC _ G */
	const char *end = ctl, *p;
	char out[512];
	size_t n = 0, alen = strlen(add);

	if (len < 5)
		return;
	while (end < raw + len - 2 && *end != ';')
		end++;
	if ((size_t)(end - ctl) + alen + 2 > sizeof(out)) {
		tio_write(STDOUT_FILENO, raw, len);	/* too long to edit */
		return;
	}
	for (p = ctl; p < end;) {
		const char *k = p;

		while (p < end && *p != ',')
			p++;
		if (!(k + 1 < p && k[1] == '=' && strchr(drop, k[0]))) {
			if (n > 0)
				out[n++] = ',';
			memcpy(out + n, k, (size_t)(p - k));
			n += (size_t)(p - k);
		}
		if (p < end)
			p++;
	}
	if (alen > 0) {
		if (n > 0)
			out[n++] = ',';
		memcpy(out + n, add, alen);
		n += alen;
	}
	tio_write(STDOUT_FILENO, raw, 3);
	tio_write(STDOUT_FILENO, out, n);
	if (payload)
		tio_write(STDOUT_FILENO, end, (size_t)(raw + len - end));
	else
		tio_write(STDOUT_FILENO, "\033\\", 2);
}

/* The screen rectangle an image of window id may occupy, and that window's
 * content origin.  In screen mode the single visible pane is the whole
 * content area.  In turbo mode it is the window's content rectangle cut to
 * the screen; the window must be the one on top, since the protocol has no
 * way to hide the part of an image another window covers.  Returns 0 when
 * the window has nowhere to draw. */
static int
gfx_window_rect(uint32_t id, int *ox, int *oy, int *right, int *bottom)
{
	*ox = 0;
	*oy = 0;
	*right = content_cols;
	*bottom = content_rows;
	if (client_mode != CLIENT_MODE_TURBO)
		return 1;
	if (wmgr) {
		struct wm_window *win = wm_find(wmgr, id);

		if (!win || win->minimized || !win->focused)
			return 0;
		*ox = win->x;
		*oy = win->y;
		if (win->x + win->w < *right)
			*right = win->x + win->w;
		if (win->y + win->h < *bottom)
			*bottom = win->y + win->h;
		return *right > 0 && *bottom > 0;
	}
	return 0;
}

/* Emit one stored command.  A display command goes at its cell, offset by
 * its window's origin and cropped to the rectangle the window may draw in:
 * a footprint that runs past that edge is written with a smaller source
 * rectangle (w=/h=, in image pixels), or a smaller cell count when it is
 * scaled into cells (c=/r=), so the part that would land on another window
 * or off the screen is never drawn.  The pixel size of a PNG sent
 * without s=/v= is read from its header; an image whose size still cannot
 * be known is not cropped but squeezed into the visible cells.  A command
 * that places nothing (a transmit, a frame, animation control) is written
 * where the cursor is.
 *
 * Anything already sent once is a re-emission and goes out quiet.  An image
 * the program named by number is re-sent under the id the host gave it, so
 * the host does not mint a second image the program never hears of.  With
 * lazy set, the host is trusted to still hold an image it was sent: only
 * its placement is written again, as a placement by id without the data,
 * asking for a reply on error (q=1) so a dropped image is found out and
 * transmitted again (see kgfx_lazy); its data, frames, and control
 * commands are skipped.  A lazy emission needs an id to place by. */
static void
kgfx_emit(struct kgfx_img *g, int lazy)
{
	struct kgfx_ctl c;
	int ox, oy, right, bottom, row = 0, col = 0;
	int cpw, cph, sw, sh, cols = 0, rows = 0, vcols, vrows;
	char add[128], drop[16];
	size_t n = 0;
	int quiet = g->sent && !g->once;
	int payload = 1;

	strcpy(drop, quiet ? "q" : "");
	if (quiet && g->num && g->id) {
		strcat(drop, "I");
		n += (size_t)snprintf(add + n, sizeof(add) - n, "i=%u,", g->id);
	}
	if (lazy && (!g->placed || g->hidden))
		return;			/* the host has the data already */
	if (!g->placed)
		goto emit;			/* nothing is placed */
	if (!gfx_window_rect(g->win, &ox, &oy, &right, &bottom))
		return;
	if (g->hidden) {
		/* the program deleted this placement but kept the image:
		 * replay carries the data only */
		strcat(drop, "a");
		n += (size_t)snprintf(add + n, sizeof(add) - n, "a=t,");
		goto emit;
	}
	row = oy + g->row;
	col = ox + g->col;
	if (row < 0 || col < 0 || row >= bottom || col >= right)
		return;

	kgfx_ctl_parse(g->raw + 2, g->len - 4, &c);
	if (!c.s || !c.v)		/* a PNG sent without s=/v= */
		vt_kgfx_image_size(g->raw + 2, g->len - 4, &c.s, &c.v);
	outer_cell_px(&cpw, &cph);
	sw = c.w ? c.w : (c.s > c.x ? c.s - c.x : 0);
	sh = c.h ? c.h : (c.v > c.y ? c.v - c.y : 0);
	if (c.c)
		cols = c.c;
	else if (sw && cpw)
		cols = (sw + cpw - 1) / cpw;
	if (c.r)
		rows = c.r;
	else if (sh && cph)
		rows = (sh + cph - 1) / cph;
	vcols = right - col;
	vrows = bottom - row;
	if (cols > vcols) {
		if (sw) {
			int nw = c.c ? sw * vcols / cols : vcols * cpw;

			if (nw > sw)
				nw = sw;
			n += (size_t)snprintf(add + n, sizeof(add) - n,
			    "w=%d,", nw);
			strcat(drop, "w");
		}
		if (c.c || !sw) {
			n += (size_t)snprintf(add + n, sizeof(add) - n,
			    "c=%d,", vcols);
			strcat(drop, "c");
		}
	}
	if (rows > vrows) {
		if (sh) {
			int nh = c.r ? sh * vrows / rows : vrows * cph;

			if (nh > sh)
				nh = sh;
			n += (size_t)snprintf(add + n, sizeof(add) - n,
			    "h=%d,", nh);
			strcat(drop, "h");
		}
		if (c.r || !sh) {
			n += (size_t)snprintf(add + n, sizeof(add) - n,
			    "r=%d,", vrows);
			strcat(drop, "r");
		}
	}
	if (lazy) {
		/* a placement by id: the transmission keys and the data go */
		strcat(drop, "aftsvSOomi");
		if (g->action == 'T')
			payload = 0;
		if (!(quiet && g->num))	/* not already added above */
			n += (size_t)snprintf(add + n, sizeof(add) - n,
			    "i=%u,", g->id);
		n += (size_t)snprintf(add + n, sizeof(add) - n, "a=p,q=1,");
		kgfx_lazy_push(g->win, g->id);
	}
	render_move_cursor(renderer, STDOUT_FILENO, row, col);
emit:
	if (n > 0 && n < sizeof(add))
		add[--n] = '\0';		/* the trailing comma */
	else
		add[0] = '\0';
	if (quiet && !lazy) {
		if (n > 0)
			strcat(add, ",");
		strcat(add, "q=2");
	}
	if (drop[0] || add[0])
		kgfx_write_edited(g->raw, g->len, drop, add, payload);
	else
		tio_write(STDOUT_FILENO, g->raw, g->len);
	g->sent = 1;
	if (!lazy)
		g->lost = 0;
}

/* window whose images are currently drawn on the outer terminal, so a switch
 * can clear them and redraw the incoming window's */
static uint32_t gfx_shown_win;

/* what pending_gfx_flush() owes the host after this frame's cells: the
 * commands recorded since the last flush, or the visible window's whole
 * store again after a full redraw wiped the images */
static int gfx_emit_new;
static int gfx_emit_all;

/* the group an image id or number belongs to in a window's store, 0 if
 * the store has not seen it */
static uint32_t
win_gfx_group_find(const struct client_window *cw, uint32_t img,
    uint32_t num)
{
	int i;

	for (i = cw->gfx_n - 1; i >= 0; i--) {
		const struct kgfx_img *g = &cw->gfx[i];

		if ((img && g->id == img) || (num && g->num == num))
			return g->grp;
	}
	return 0;
}

/* the host's id for an image in a window's store, 0 while unknown; the
 * command that opened it carries the id, its continuation chunks none */
static uint32_t
win_gfx_group_id(const struct client_window *cw, uint32_t grp)
{
	int i;

	for (i = 0; i < cw->gfx_n; i++)
		if (cw->gfx[i].grp == grp && cw->gfx[i].id)
			return cw->gfx[i].id;
	return 0;
}

/* drop every command of one image from a window's store */
static void
win_gfx_drop_group(struct client_window *cw, uint32_t grp)
{
	int i = 0, k = 0;

	for (i = 0; i < cw->gfx_n; i++) {
		if (cw->gfx[i].grp == grp) {
			cw->gfx_bytes -= cw->gfx[i].len;
			free(cw->gfx[i].raw);
		} else {
			cw->gfx[k++] = cw->gfx[i];
		}
	}
	cw->gfx_n = k;
	if (cw->gfx_open_grp == grp)
		cw->gfx_open_grp = 0;
}

/* drop the i'th command alone (a placement, or a query or delete already
 * sent) */
static void
win_gfx_drop_at(struct client_window *cw, int i)
{
	cw->gfx_bytes -= cw->gfx[i].len;
	free(cw->gfx[i].raw);
	memmove(cw->gfx + i, cw->gfx + i + 1,
	    (size_t)(cw->gfx_n - i - 1) * sizeof(cw->gfx[0]));
	cw->gfx_n--;
}

/* Append a command to a window's store and have it sent after this
 * frame's cells.  The store owns the bytes.  A continuation chunk (m=1
 * follow-ups carry no action, id, or number) joins the image whose
 * transmit is still open; anything else joins the image its id or number
 * names, or starts a new one.  Older images are evicted past the byte cap,
 * the newest never, so a large image still shows at least once. */
static void
win_gfx_add(struct client_window *cw, int row, int col, int introducer,
    const char *data, size_t len, const struct kgfx_ctl *c)
{
	struct kgfx_img *g;
	char *raw;
	uint32_t grp;
	int cont = !c->action && !c->img && !c->num && cw->gfx_open_grp;

	if (cw->gfx_n >= cw->gfx_cap) {
		int ncap = cw->gfx_cap ? cw->gfx_cap * 2 : 64;
		struct kgfx_img *ng = realloc(cw->gfx,
		    (size_t)ncap * sizeof(*ng));

		if (!ng)
			return;
		cw->gfx = ng;
		cw->gfx_cap = ncap;
	}
	raw = malloc(len + 4);
	if (!raw)
		return;
	raw[0] = '\033';
	raw[1] = (char)introducer;
	memcpy(raw + 2, data, len);
	raw[len + 2] = '\033';
	raw[len + 3] = '\\';

	if (cont)
		grp = cw->gfx_open_grp;
	else if ((grp = win_gfx_group_find(cw, c->img, c->num)) == 0)
		grp = ++cw->gfx_grp_next;
	cw->gfx_open_grp = c->more ? grp : 0;

	g = &cw->gfx[cw->gfx_n++];
	memset(g, 0, sizeof(*g));
	g->raw = raw;
	g->len = len + 4;
	g->row = row;
	g->col = col;
	g->num = c->num;
	g->id = c->img;
	g->plc = c->plc;
	g->grp = grp;
	g->win = cw->id;
	g->action = c->action;
	g->placed = (c->action == 'T' || c->action == 'p');
	g->once = (c->action == 'q' || c->action == 'd');
	cw->gfx_bytes += g->len;
	gfx_emit_new = 1;

	while (cw->gfx_bytes > KGFX_STORE_BYTES_MAX && cw->gfx[0].grp != grp)
		win_gfx_drop_group(cw, cw->gfx[0].grp);
}

/* Apply a delete command (a=d) to the commands before index upto in a
 * window's store, so a replay does not bring back what the program
 * removed.  It runs as the delete is written to the host, so everything it
 * touches has been sent and the host sees the same order the program
 * produced.  Returns how many entries it removed.  A lowercase target removes
 * placements and keeps the image data: a placement-only command goes, a
 * transmit-and-display one stays as data.  An uppercase target frees the
 * image, so its whole group goes.  Targets by cell, column, row, or
 * z-range are not modelled; the host still gets the command. */
static int
win_gfx_delete(struct client_window *cw, const struct kgfx_ctl *c, int upto)
{
	int tgt = c->del ? c->del : 'a';
	int lower = (tgt >= 'a' && tgt <= 'z');
	int sel = lower ? tgt : tgt - 'A' + 'a';
	int i = 0, before = cw->gfx_n;

	if (sel != 'a' && sel != 'i' && sel != 'n' && sel != 'p')
		return 0;
	while (i < upto) {
		struct kgfx_img *g = &cw->gfx[i];
		int hit;

		switch (sel) {
		case 'a': hit = 1;					break;
		case 'i': hit = (g->id == c->img);			break;
		case 'n': hit = (g->num == c->num);			break;
		default:  hit = (g->id == c->img && g->plc == c->plc);	break;
		}
		if (!hit || g->once) {
			i++;
		} else if (!lower) {
			int n = cw->gfx_n;

			win_gfx_drop_group(cw, g->grp);
			upto -= n - cw->gfx_n;
			i = 0;
		} else if (!g->placed) {
			i++;
		} else if (g->action == 'T' && (g->id || g->num)) {
			g->hidden = 1;		/* re-placeable by id: keep data */
			i++;
		} else {
			win_gfx_drop_at(cw, i);	/* placement only, or anonymous */
			upto--;
		}
	}
	return before - cw->gfx_n;
}

static void
win_gfx_free(struct client_window *cw)
{
	int i;

	for (i = 0; i < cw->gfx_n; i++)
		free(cw->gfx[i].raw);
	free(cw->gfx);
	cw->gfx = NULL;
	cw->gfx_n = 0;
	cw->gfx_cap = 0;
	cw->gfx_bytes = 0;
	cw->gfx_open_grp = 0;
}

/* DCS passthrough: forward SIXEL and other DCS sequences to the outer
 * terminal when the source pane is fullscreen (single pane, no splits).
 * Kitty graphics are recorded instead of written, so pending_gfx_flush()
 * can emit them at render time anchored to their cell. */
static void
dcs_passthru(void *ctx, int introducer, const char *data, size_t len)
{
	uint32_t id = (uint32_t)(uintptr_t)ctx;
	struct client_window *cw = cwin_find(id);
	char intro[2];

	int single = tilemgr && tile_pane_count(tilemgr) == 1;
	int turbo = client_mode == CLIENT_MODE_TURBO && wmgr != NULL;

	if (!watching)
		return;

	/* kitty graphics from the focused window: record for render-time
	 * emission at the current cell, then advance the cursor past the
	 * image so the following output flows below it.  In turbo mode the
	 * focused window is the one on top, and kgfx_emit() crops the image
	 * to it; other DCS content has no crop, so it still needs the single
	 * fullscreen pane below. */
	if ((single || turbo) && introducer == '_' && len >= 1 &&
	    data[0] == 'G' && cw && watched_id == id) {
		struct kgfx_ctl c;
		int cpw, cph;

		kgfx_ctl_parse(data, len, &c);
		outer_cell_px(&cpw, &cph);
		win_gfx_add(cw, cw->vt->cursor_row, cw->vt->cursor_col,
		    introducer, data, len, &c);
		vt_kgfx_account(cw->vt, data, len, cpw, cph);
		/* the host answers unless told not to; remember who asked
		 * so stdin_kgfx_reply() can hand the answer back */
		if (c.quiet < 2)
			kgfx_pend_push(id, c.num, c.img);
		need_render = 1;
		return;
	}

	if (!single)
		return;

	/* other DCS/APC (SIXEL, etc.): forward verbatim as before */
	intro[0] = '\033';
	intro[1] = (char)introducer;
	tio_write(STDOUT_FILENO, intro, 2);
	tio_write(STDOUT_FILENO, data, len);
	tio_write(STDOUT_FILENO, "\033\\", 2);
}

/* The hosting terminal's default foreground and background, as the X11
 * color specs it reported ("rgb:rrrr/gggg/bbbb"), or "" while unknown.
 *
 * Programs ask for these with OSC 10/11 queries, and they expect the
 * answer in order with the DA1 reply they send right after as a sentinel.
 * The client cannot keep that order by relaying the question to the
 * terminal: the mserver's VT answers DA1 at once, and the relayed reply
 * arrives after the program has stopped listening, landing on the shell's
 * command line as "^[]11;rgb:...". So the client asks the terminal at
 * startup, again on a session switch and after roaming, and reports the
 * answers to every mserver, whose VT then answers such queries itself
 * (IPC_MSG_TERM_COLORS). A window's own OSC 10/11 query
 * is dropped here rather than relayed. */
static char term_fg[64];
static char term_bg[64];
static time_t term_reply_asked;	/* when the startup query went out, else 0 */

/* how long after asking the terminal its replies are still expected */
#define TERM_COLOR_WAIT_SEC 3

/* a terminal reply to the startup color query is on its way: a partial
 * one at the tail of stdin may be held for its remaining bytes */
static int
term_reply_expected(void)
{
	return term_reply_asked != 0 &&
	    time(NULL) - term_reply_asked <= TERM_COLOR_WAIT_SEC;
}

static void
term_colors_send(struct mconn *mc)
{
	char payload[sizeof(term_fg) + sizeof(term_bg)];
	size_t fl = strlen(term_fg) + 1;
	size_t bl = strlen(term_bg) + 1;

	if (!term_fg[0] && !term_bg[0])
		return;
	memcpy(payload, term_fg, fl);
	memcpy(payload + fl, term_bg, bl);
	mconn_ipc_send(mc, IPC_MSG_TERM_COLORS, payload, (uint32_t)(fl + bl));
}

static void
term_colors_send_all(void)
{
	int i;

	for (i = 0; i < mconn_count; i++)
		term_colors_send(&mconns[i]);
}

/* an OSC reply from the terminal, as the payload between ESC ] and the
 * terminator: keep a color answer and pass it on to the mservers */
static void
term_color_learn(const char *data, size_t len)
{
	int num = 0;
	size_t i;
	char *dst;

	for (i = 0; i < len && data[i] >= '0' && data[i] <= '9'; i++)
		num = num * 10 + (data[i] - '0');
	if (i == 0 || i >= len || data[i] != ';')
		return;
	if (num == 10)
		dst = term_fg;
	else if (num == 11)
		dst = term_bg;
	else
		return;
	i++;
	if (len - i == 0 || len - i >= sizeof(term_fg))
		return;
	memcpy(dst, data + i, len - i);
	dst[len - i] = '\0';
	term_colors_send_all();
}

/* ask the terminal for its default colors; the replies arrive on stdin
 * and are picked out by stdin_osc_extract() */
static void
term_colors_query(void)
{
	tio_write(STDOUT_FILENO, "\033]10;?\033\\\033]11;?\033\\", 16);
	term_reply_asked = time(NULL);
}

/* Ask the terminal its cell pixel size when its winsize does not say:
 * CSI 16 t reports the cell size and CSI 14 t the text area size, which
 * divided by the row and column count gives the same.  Both are sent;
 * a terminal that knows neither stays silent.  Kitty graphics need the
 * size to place the cursor below an image shown at natural size. */
static void
term_cell_px_query(void)
{
	struct winsize ws;

	if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 &&
	    ws.ws_xpixel > 0 && ws.ws_ypixel > 0)
		return;
	tio_write(STDOUT_FILENO, "\033[16t\033[14t", 10);
	term_reply_asked = time(NULL);
}

/* the terminal's answer to a size query, as the CSI parameters before the
 * final t ("6;h;w" for a cell size, "4;h;w" for the text area): keep the
 * cell size and, when it changed, tell the mservers so their ptys carry
 * the new pixel dimensions */
static void
term_cell_learn(const char *data, size_t len)
{
	int n[3] = { 0, 0, 0 };
	int k = 0, pw, ph;
	size_t i;

	for (i = 0; i < len && k < 3; i++) {
		if (data[i] == ';')
			k++;
		else if (data[i] >= '0' && data[i] <= '9')
			n[k] = n[k] * 10 + (data[i] - '0');
		else
			return;
	}
	if (n[0] == 6) {
		ph = n[1];
		pw = n[2];
	} else if (n[0] == 4 && term_cell_src != 6 &&
	    content_rows > 0 && content_cols > 0) {
		ph = n[1] / content_rows;
		pw = n[2] / content_cols;
	} else {
		return;
	}
	if (pw <= 0 || ph <= 0)
		return;
	term_cell_src = n[0];
	if (pw == term_cell_pw && ph == term_cell_ph)
		return;
	term_cell_pw = pw;
	term_cell_ph = ph;
	micro_resize_all(content_rows, content_cols);
}

/* OSC passthrough: forward desktop-notification OSCs (kitty OSC 99, the
 * simple OSC 9 form, OSC 777 "notify") and OSC 52 clipboard writes from any
 * window to the outer terminal. None of these expects an answer. */
static void
osc_passthru(void *ctx, const char *data, size_t len)
{
	int num = 0;
	size_t i;

	(void)ctx;

	/* parse the leading "N;" selector */
	for (i = 0; i < len && data[i] >= '0' && data[i] <= '9'; i++)
		num = num * 10 + (data[i] - '0');
	if (i == 0 || i >= len || data[i] != ';')
		return;

	if (num == 52) {
		/* OSC 52 set-clipboard, "52;<sel>;<b64>": forward a window's
		 * copy to the outer terminal's system clipboard. A read
		 * request ("52;<sel>;?") would make the terminal reply to our
		 * stdin, which we do not route back, so drop it. */
		const char *semi2 = memchr(data + i + 1, ';', len - i - 1);
		size_t dlen;

		if (!semi2)
			return;			/* malformed: no data field */
		dlen = (size_t)(data + len - (semi2 + 1));
		if (dlen == 1 && semi2[1] == '?')
			return;			/* read request */
		/* a viewer does not want its clipboard replaced by what
		 * someone else copied: only the client holding the keyboard
		 * passes a copy on to its terminal */
		if (client_role != IPC_ROLE_WRITE)
			return;
	} else if (num != 9 && num != 99 && num != 777) {
		return;
	}

	if (!watching)
		return;

	/* re-wrap as ESC ] <data> ST for the host terminal */
	tio_write(STDOUT_FILENO, "\033]", 2);
	tio_write(STDOUT_FILENO, data, len);
	tio_write(STDOUT_FILENO, "\033\\", 2);
}

static void window_bell(void *ctx);

static struct client_window *
cwin_add_sized(uint32_t id, int rows, int cols)
{
	struct client_window *cw;

	if (cwin_count >= CLIENT_WIN_MAX)
		return NULL;
	cw = &cwins[cwin_count];
	cw->id = id;
	cw->vt = vt_state_new(rows, cols, SCROLLBACK_LINES);
	if (!cw->vt)
		return NULL;
	vt_state_set_altscreen_scrollback(cw->vt, altscreen_scrollback);
	cw->parser = vt_parse_new(vt_ops_default(), cw->vt);
	if (!cw->parser) {
		vt_state_free(cw->vt);
		return NULL;
	}
	vt_parse_set_dcs_cb(cw->parser, dcs_passthru, (void *)(uintptr_t)id);
	vt_parse_set_osc_cb(cw->parser, osc_passthru, (void *)(uintptr_t)id);
	vt_state_set_bell_cb(cw->vt, window_bell, (void *)(uintptr_t)id);
	cw->pred = predict_new();
	cw->keep_open = -1;	/* inherit global default */
	cw->dead = 0;
	cw->scroll_lock = 0;
	cw->input_lock = 0;
	cw->mouse_passthru = 0;
	cw->gfx = NULL;		/* no recorded graphics yet (reused slot) */
	cw->gfx_n = 0;
	cw->gfx_cap = 0;
	cw->gfx_bytes = 0;
	cw->gfx_grp_next = 0;
	cw->gfx_open_grp = 0;
	cwin_count++;
	return cw;
}

static struct client_window *
cwin_add(uint32_t id)
{
	return cwin_add_sized(id, content_rows, content_cols);
}

static void
cwin_remove(uint32_t id)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		if (cwins[i].id == id) {
			/* drop any layout reference before freeing the vt so
			 * a stale leaf/window cannot dereference a dangling
			 * pointer during a later composite. */
			if (tilemgr)
				tile_forget_vt(tilemgr, cwins[i].vt);
			if (wmgr)
				wm_forget_vt(wmgr, cwins[i].vt);
			predict_free(cwins[i].pred);
			vt_parse_free(cwins[i].parser);
			vt_state_free(cwins[i].vt);
			/* clear this window's images from the outer terminal if
			 * they are the ones currently shown, then release them */
			if (cwins[i].gfx_n > 0 && gfx_shown_win == id) {
				tio_write(STDOUT_FILENO,
				    "\033_Ga=d,d=a\033\\", 12);
				gfx_shown_win = 0;
			}
			kgfx_pend_drop_win(id);
			kgfx_lazy_drop_win(id);
			win_gfx_free(&cwins[i]);
			cwins[i] = cwins[--cwin_count];
			return;
		}
	}
}

static void
cwin_free_all(void)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		if (tilemgr)
			tile_forget_vt(tilemgr, cwins[i].vt);
		if (wmgr)
			wm_forget_vt(wmgr, cwins[i].vt);
		predict_free(cwins[i].pred);
		vt_parse_free(cwins[i].parser);
		vt_state_free(cwins[i].vt);
		win_gfx_free(&cwins[i]);
	}
	cwin_count = 0;
}

static void
cwin_resize_all(int rows, int cols)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		predict_reset(cwins[i].pred, cwins[i].vt);
		vt_state_resize(cwins[i].vt, rows, cols);
	}
}

/* ---- prefix timeout ---- */

static int prefix_timer_id = -1;

static void
on_prefix_timeout(struct keys *k, void *arg)
{
	(void)k;
	(void)arg;

	if (client_mode != CLIENT_MODE_MINIMAL)
		menu_show();
}

static void
on_dblclick_timeout(struct iox_loop *lp, void *arg)
{
	(void)lp;
	(void)arg;

	sel_click_count = 0;
	sel_dblclick_timer_id = -1;
}

static void
on_prefix_timer(struct iox_loop *lp, void *arg)
{
	(void)lp;
	(void)arg;

	prefix_timer_id = -1;
	keys_timeout_expired(keybinds);
}

static void
sync_prefix_timer(struct iox_loop *lp)
{
	int want = keys_get_timeout(keybinds);

	if (want >= 0 && prefix_timer_id < 0)
		prefix_timer_id = iox_timer_add(lp, want,
		    on_prefix_timer, NULL);
	else if (want < 0 && prefix_timer_id >= 0) {
		iox_timer_remove(lp, prefix_timer_id);
		prefix_timer_id = -1;
	}
}

/* ---- turbo mode state ---- */

static int turbo_need_full;	/* next render should be full redraw */

/* cascade offset for new turbo windows */
#define TURBO_CASCADE_DX	2
#define TURBO_CASCADE_DY	1
static int cascade_x = 2, cascade_y = 2;

/* ---- terminal mode forwarding ---- */

#define FORWARD_MODES (VT_MODE_DECCKM | VT_MODE_DECKPAM)
static unsigned synced_modes;
static int synced_cursor_shape;
static int synced_kitty_kbd;
static int synced_modify_other_keys;

static void
emit_mode(int mode, int on)
{
	char buf[16];
	int len;

	if (on)
		len = txl_decset(buf, sizeof(buf), mode);
	else
		len = txl_decrst(buf, sizeof(buf), mode);
	if (len > 0)
		tio_write(STDOUT_FILENO, buf, (size_t)len);
}

static void
emit_cursor_shape(int shape)
{
	char buf[16];
	int len;

	len = snprintf(buf, sizeof(buf), "\033[%d q", shape);
	if (len > 0)
		tio_write(STDOUT_FILENO, buf, (size_t)len);
}

static void
sync_terminal_modes(unsigned new_modes)
{
	unsigned changed = (synced_modes ^ new_modes) & FORWARD_MODES;

	if (!changed)
		return;

	if (changed & VT_MODE_DECCKM)
		emit_mode(1, new_modes & VT_MODE_DECCKM);
	if (changed & VT_MODE_DECKPAM) {
		const char *s = (new_modes & VT_MODE_DECKPAM) ?
		    "\033=" : "\033>";
		tio_write(STDOUT_FILENO, s, 2);
	}
	tio_flush(STDOUT_FILENO);
	synced_modes = new_modes & FORWARD_MODES;
}

static void
sync_cursor_shape(int shape)
{
	if (shape == synced_cursor_shape)
		return;
	emit_cursor_shape(shape);
	tio_flush(STDOUT_FILENO);
	synced_cursor_shape = shape;
}

static void
sync_keyboard_proto(struct vt_state *st)
{
	int flags = st->kitty_kbd_flags;
	int mok = st->modify_other_keys;
	char buf[32];
	int n;
	int dirty = 0;

	if (flags != synced_kitty_kbd) {
		/*
		 * Mirror the focused window's effective flags with a set
		 * (CSI = flags u), not a push (CSI > flags u).  The outer
		 * terminal is a single surface we fully own, so we track one
		 * value.  Pushing on every change grows the outer terminal's
		 * kitty flag stack without bound; a later single pop then
		 * leaves a stale enhanced-keyboard entry active, which can
		 * make Enter report as CSI 13 u so plain apps never see a
		 * newline.
		 */
		n = snprintf(buf, sizeof(buf), "\033[=%du", flags);
		tio_write(STDOUT_FILENO, buf, n);
		synced_kitty_kbd = flags;
		dirty = 1;
	}

	if (mok != synced_modify_other_keys) {
		n = snprintf(buf, sizeof(buf),
		    "\033[>4;%dm", mok);
		tio_write(STDOUT_FILENO, buf, n);
		synced_modify_other_keys = mok;
		dirty = 1;
	}

	if (dirty)
		tio_flush(STDOUT_FILENO);
}

static void
reset_terminal_modes(void)
{
	int dirty = synced_modes || synced_cursor_shape;

	if (synced_modes & VT_MODE_DECCKM)
		emit_mode(1, 0);
	if (synced_modes & VT_MODE_DECKPAM) {
		tio_write(STDOUT_FILENO, "\033>", 2);
		dirty = 1;
	}
	if (synced_cursor_shape != 0)
		emit_cursor_shape(0);
	if (synced_kitty_kbd) {
		tio_write(STDOUT_FILENO, "\033[=0u", 5);
		synced_kitty_kbd = 0;
		dirty = 1;
	}
	if (synced_modify_other_keys) {
		tio_write(STDOUT_FILENO, "\033[>4;0m", 7);
		synced_modify_other_keys = 0;
		dirty = 1;
	}
	if (dirty)
		tio_flush(STDOUT_FILENO);
	synced_modes = 0;
	synced_cursor_shape = 0;
}

static int cursor_visible = -1; /* -1 = unknown, 0 = hidden, 1 = shown */
static void turbo_cursor(int *row, int *col, int *vis);

/* set once the terminal is in raw/application mode (cursor hidden, mouse
 * and bracketed paste enabled); gates the terminal restore in
 * attach_cleanup so an early exit before setup does not emit stray
 * resets, and a restore is never done twice. */
static int term_setup_done;

/* set outer terminal cursor visibility, emitting only on state change */
static void
set_cursor_vis(int visible)
{
	const char *s;

	if (visible == cursor_visible)
		return;
	if (visible)
		s = txl_str(txl, TXL_CNORM);
	else
		s = txl_str(txl, TXL_CIVIS);
	if (s)
		tio_write(STDOUT_FILENO, s, strlen(s));
	cursor_visible = visible;
}

/* query whether the application wants cursor visible */
static int
app_cursor_vis(void)
{
	if (client_mode == CLIENT_MODE_TURBO) {
		int row, col, vis;

		turbo_cursor(&row, &col, &vis);
		return vis;
	}
	if (tilemgr) {
		int row, col, vis;

		tile_cursor(tilemgr, &row, &col, &vis);
		return vis;
	}
	return 0;
}

static void
update_content_size(int rows, int cols)
{
	content_cols = cols;
	content_rows = taskbar_visible ? rows - 1 : rows;
	if (content_rows < 1)
		content_rows = 1;
}

/* ---- mouse mode ---- */

static int mouse_enabled;

static void
enable_mouse(void)
{
	char buf[32];
	int len, mode;

	/* 1002 = button-motion tracking (needed for drag-select and
	 * turbo window move/resize). all modes need it now. */
	mode = 1002;

	len = txl_decset(buf, sizeof(buf), mode);
	if (len > 0)
		tio_write(STDOUT_FILENO, buf, (size_t)len);
	len = txl_decset(buf, sizeof(buf), 1006);
	if (len > 0)
		tio_write(STDOUT_FILENO, buf, (size_t)len);
	tio_flush(STDOUT_FILENO);
	mouse_enabled = mode;
}

static void
disable_mouse(void)
{
	char buf[32];
	int len;

	if (!mouse_enabled)
		return;
	len = txl_decrst(buf, sizeof(buf), 1006);
	if (len > 0)
		tio_write(STDOUT_FILENO, buf, (size_t)len);
	len = txl_decrst(buf, sizeof(buf), mouse_enabled);
	if (len > 0)
		tio_write(STDOUT_FILENO, buf, (size_t)len);
	tio_flush(STDOUT_FILENO);
	mouse_enabled = 0;
}

/* ---- turbo mode helpers ---- */

/* compute cursor position in turbo mode: focused window's VT cursor
 * offset by window position on screen. hides cursor if no focused window. */
static void
turbo_cursor(int *row, int *col, int *vis)
{
	int i, n;

	n = wm_count(wmgr);
	for (i = 0; i < n; i++) {
		struct wm_window *win = wm_window_at(wmgr, i);

		if (!win || !win->focused || !win->vt)
			continue;
		*row = win->y + win->vt->cursor_row;
		*col = win->x + win->vt->cursor_col;
		*vis = (win->vt->modes & VT_MODE_CURSOR_VIS) ? 1 : 0;
		return;
	}
	*row = 0;
	*col = 0;
	*vis = 0;
}

/* emit graphics commands recorded during parsing, after the cells have been
 * drawn and the cursor positioned: the new ones, or the visible window's
 * whole store again when a full redraw wiped the images.  Each display
 * command is written at its cell offset by its window's origin and cropped
 * to the window (kgfx_emit); the writes move the outer cursor, so tracking
 * is invalidated and the cursor is put back where the rendered content
 * expects it (crow/ccol).  A query or delete is forgotten once sent.  An
 * image the host already holds is only placed again when lazy replay is
 * on, unless the host said it lost it; one it has not seen, or one whose
 * id is unknown, is transmitted in full. */
static void
pending_gfx_flush(int crow, int ccol)
{
	struct client_window *cw;
	int i, moved = 0;

	if (!gfx_emit_new && !gfx_emit_all)
		return;
	cw = cwin_find(watched_id);
	if (cw) {
		for (i = 0; i < cw->gfx_n; i++) {
			struct kgfx_img *g = &cw->gfx[i];

			if (!gfx_emit_all && g->sent && !g->lost)
				continue;
			kgfx_emit(g, gfx_replay_lazy && g->sent && !g->lost &&
			    win_gfx_group_id(cw, g->grp) != 0);
			moved |= g->placed;
			if (g->action == 'd') {
				struct kgfx_ctl c;

				kgfx_ctl_parse(g->raw + 2, g->len - 4, &c);
				i -= win_gfx_delete(cw, &c, i);
			}
		}
		i = 0;
		while (i < cw->gfx_n) {
			if (cw->gfx[i].once && cw->gfx[i].sent)
				win_gfx_drop_at(cw, i);
			else
				i++;
		}
	}
	gfx_emit_new = 0;
	gfx_emit_all = 0;
	if (moved) {
		render_invalidate_cursor(renderer);
		render_move_cursor(renderer, STDOUT_FILENO, crow, ccol);
	}
}

/* Have the visible window's image store re-emitted.  After a full redraw
 * this is mandatory: it emitted ED, which the outer terminal treats as
 * deleting every image (each is anchored to a now-cleared cell).  On a
 * diff redraw it is needed only when the visible window changed without
 * one, in which case the old window's images are deleted first. */
static void
gfx_replay_queue(int full)
{
	if (!full) {
		if (watched_id == gfx_shown_win)
			return;
		tio_write(STDOUT_FILENO, "\033_Ga=d,d=a\033\\", 12);
		render_invalidate_cursor(renderer);
	}
	gfx_emit_all = 1;
	gfx_shown_win = watched_id;
}

static void
turbo_render(void)
{
	int crow, ccol, cvis;

	if (sel_active())
		wm_invalidate(wmgr);
	wm_composite(wmgr, theme);
	if (sel_active())
		sel_highlight(wm_screen_mut(wmgr),
		    wm_rows(wmgr), wm_cols(wmgr));
	wm_update_dirty(wmgr);
	turbo_cursor(&crow, &ccol, &cvis);

	if (turbo_need_full) {
		render_cells_full(renderer, STDOUT_FILENO,
		    wm_screen(wmgr), wm_rows(wmgr), wm_cols(wmgr),
		    crow, ccol, cvis);
		turbo_need_full = 0;
		gfx_replay_queue(1);
	} else {
		gfx_replay_queue(0);
		render_cells_diff(renderer, STDOUT_FILENO,
		    wm_screen(wmgr), wm_rows(wmgr), wm_cols(wmgr),
		    crow, ccol, cvis, wm_row_dirty(wmgr));
	}
	pending_gfx_flush(crow, ccol);
}

/* callback for overlay_pop in turbo mode -- recomposite the full
 * screen instead of erasing from vt->buf (which is a single window's
 * buffer, not the composited screen). */
static void
turbo_repaint(void)
{
	int crow, ccol, cvis;

	turbo_need_full = 1;
	taskbar_invalidate();
	turbo_render();
	if (taskbar_visible)
		render_taskbar(STDOUT_FILENO,
		    content_rows + 1, content_cols);
	turbo_cursor(&crow, &ccol, &cvis);
	render_move_cursor(renderer, STDOUT_FILENO, crow, ccol);
	set_cursor_vis(cvis);
	tio_flush(STDOUT_FILENO);
}

/* ---- tiled mode helpers ---- */

static void
tiled_render(void)
{
	int crow, ccol, cvis;

	tile_composite(tilemgr);
	if (sel_active())
		sel_highlight(tile_screen_mut(tilemgr),
		    tile_rows(tilemgr), tile_cols(tilemgr));
	tile_update_dirty(tilemgr);
	tile_cursor(tilemgr, &crow, &ccol, &cvis);

	if (tile_need_full) {
		render_cells_full(renderer, STDOUT_FILENO,
		    tile_screen(tilemgr), tile_rows(tilemgr),
		    tile_cols(tilemgr), crow, ccol, cvis);
		tile_need_full = 0;

		gfx_replay_queue(1);
	} else {
		gfx_replay_queue(0);
		render_cells_diff(renderer, STDOUT_FILENO,
		    tile_screen(tilemgr), tile_rows(tilemgr),
		    tile_cols(tilemgr), crow, ccol, cvis,
		    tile_row_dirty(tilemgr));
	}

	pending_gfx_flush(crow, ccol);
}

static void
tiled_repaint(void)
{
	int crow, ccol, cvis;

	tile_need_full = 1;
	taskbar_invalidate();
	tiled_render();
	if (taskbar_visible)
		render_taskbar(STDOUT_FILENO,
		    content_rows + 1, content_cols);
	tile_cursor(tilemgr, &crow, &ccol, &cvis);
	render_move_cursor(renderer, STDOUT_FILENO, crow, ccol);
	set_cursor_vis(cvis);
	tio_flush(STDOUT_FILENO);
}

/* ---- scrollback viewer ---- */

static int copy_win_rect(int *x, int *y, int *w, int *h);

/* return the client_window we entered scrollback on */
static struct client_window *
scrollback_cwin(void)
{
	return cwin_find(scrollback_win_id);
}

/* enter scrollback mode on the focused window */
static void
scrollback_enter(void)
{
	struct client_window *cw;
	struct vt_buf *primary;
	int rows, cols;

	cw = cwin_focused();
	if (!cw || !cw->vt)
		return;

	primary = cw->vt->targets[VT_TARGET_PRIMARY];
	rows = vt_buf_rows(primary);
	cols = vt_buf_cols(primary);

	/* create or resize the scrollback scratch buffer */
	if (!cw->vt->targets[VT_TARGET_SCROLLBACK])
		cw->vt->targets[VT_TARGET_SCROLLBACK] =
		    vt_buf_new(rows, cols, 0);
	else
		vt_buf_resize(cw->vt->targets[VT_TARGET_SCROLLBACK],
		    rows, cols);

	/* create the scrollback taskbar on first use */
	if (!scrollback_sb) {
		scrollback_sb = taskbar_new();
		taskbar_set_format(scrollback_sb,
		    " [scrollback ${offset}/${total} -- q to exit]");
	}

	if (sel_active()) {
		sel_clear();
		turbo_need_full = 1;
		tile_need_full = 1;
	}

	scrollback_mode = 1;
	scrollback_offset = 0;
	scrollback_win_id = cw->id;

	/* place the copy cursor at the top-left of the visible content */
	copy_selecting = 0;
	copy_gran = SEL_MODE_CHAR;
	{
		int wx, wy, ww, wh;

		if (copy_win_rect(&wx, &wy, &ww, &wh) == 0) {
			copy_cur_row = wy;
			copy_cur_col = wx;
		} else {
			copy_cur_row = 0;
			copy_cur_col = 0;
		}
	}

	/* show scrollbar in turbo mode */
	if (client_mode == CLIENT_MODE_TURBO && wmgr) {
		int sb_lines = vt_buf_scrollback_lines(primary);
		int total = sb_lines + rows;
		float len = (total > 0) ?
		    (float)rows / (float)total : 1.0f;

		wm_set_scroll(wmgr, cw->id, 1.0f, len);
	}
}

/* leave scrollback mode, restoring the window's render target */
static void
scrollback_leave(void)
{
	struct client_window *cw;

	if (sel_active())
		sel_clear();

	cw = scrollback_cwin();
	if (cw && cw->vt)
		vt_state_set_target(cw->vt, VT_TARGET_PRIMARY);

	/* hide scrollbar in turbo mode */
	if (client_mode == CLIENT_MODE_TURBO && wmgr)
		wm_set_scroll(wmgr, scrollback_win_id, 0.0f, 0.0f);

	scrollback_mode = 0;
	scrollback_offset = 0;
	scrollback_win_id = 0;
	copy_selecting = 0;

	tile_need_full = 1;
	turbo_need_full = 1;
	need_render = 1;
	need_taskbar = 1;
}

/* resolve the content rectangle of the window we are viewing in
 * scrollback.  returns 0 on success, -1 if it cannot be found. */
static int
copy_win_rect(int *x, int *y, int *w, int *h)
{
	if (client_mode == CLIENT_MODE_TURBO) {
		struct wm_window *win = wmgr ?
		    wm_find(wmgr, scrollback_win_id) : NULL;

		if (!win)
			return -1;
		*x = win->x;
		*y = win->y;
		*w = win->w;
		*h = win->h;
		return 0;
	}
	if (tilemgr &&
	    tile_pane_geometry(tilemgr, scrollback_win_id, x, y, w, h) == 0)
		return 0;
	return -1;
}

/* extend the active copy selection to the copy cursor, honoring the
 * current granularity. */
static void
copy_extend(void)
{
	if (!copy_selecting)
		return;
	if (copy_gran == SEL_MODE_LINE)
		sel_update_line(copy_cur_row);
	else
		sel_update(copy_cur_row, copy_cur_col);
	turbo_need_full = 1;
	tile_need_full = 1;
}

/* scroll the scrollback view by delta lines (positive = older),
 * clamped to the available history. */
static void
copy_scroll(int delta)
{
	struct client_window *cw = scrollback_cwin();
	struct vt_buf *primary;
	int maxoff;

	if (!cw || !cw->vt)
		return;
	primary = cw->vt->targets[VT_TARGET_PRIMARY];
	maxoff = primary ? vt_buf_scrollback_lines(primary) : 0;
	scrollback_offset += delta;
	if (scrollback_offset < 0)
		scrollback_offset = 0;
	if (scrollback_offset > maxoff)
		scrollback_offset = maxoff;
}

/* move the copy cursor one row (dir -1 up, +1 down).  when not
 * selecting, moving past a vertical edge scrolls the view instead. */
static void
copy_move_vert(int dir)
{
	int wx, wy, ww, wh;

	if (copy_win_rect(&wx, &wy, &ww, &wh) != 0)
		return;
	if (dir < 0) {
		if (copy_cur_row > wy)
			copy_cur_row--;
		else if (!copy_selecting)
			copy_scroll(1);
	} else {
		if (copy_cur_row < wy + wh - 1)
			copy_cur_row++;
		else if (!copy_selecting)
			copy_scroll(-1);
	}
	copy_extend();
}

/* move the copy cursor one column (dir -1 left, +1 right),
 * clamped to the window content. */
static void
copy_move_horiz(int dir)
{
	int wx, wy, ww, wh;

	if (copy_win_rect(&wx, &wy, &ww, &wh) != 0)
		return;
	if (dir < 0) {
		if (copy_cur_col > wx)
			copy_cur_col--;
	} else {
		if (copy_cur_col < wx + ww - 1)
			copy_cur_col++;
	}
	copy_extend();
}

/* set (or re-anchor) the selection mark at the copy cursor and begin
 * extending with the given granularity.  switching granularity while
 * selecting keeps the original anchor. */
static void
copy_start(enum sel_mode gran)
{
	int wx, wy, ww, wh;

	if (copy_win_rect(&wx, &wy, &ww, &wh) != 0)
		return;
	if (!copy_selecting) {
		copy_anchor_row = copy_cur_row;
		copy_anchor_col = copy_cur_col;
	}
	copy_gran = gran;
	copy_selecting = 1;
	if (gran == SEL_MODE_LINE)
		sel_begin_line(scrollback_win_id, copy_anchor_row, wx, ww);
	else if (gran == SEL_MODE_BLOCK)
		sel_begin_block(scrollback_win_id, copy_anchor_row,
		    copy_anchor_col, wx, ww);
	else
		sel_begin(scrollback_win_id, copy_anchor_row,
		    copy_anchor_col, wx, ww);
	copy_extend();
	turbo_need_full = 1;
	tile_need_full = 1;
}

/* copy the active selection to the clipboard and leave scrollback. */
static void
copy_yank(void)
{
	const struct vt_cell *scr;
	int nr, nc;

	if (!copy_selecting) {
		scrollback_leave();
		return;
	}
	if (client_mode == CLIENT_MODE_TURBO) {
		scr = wm_screen(wmgr);
		nr = wm_rows(wmgr);
		nc = wm_cols(wmgr);
	} else {
		scr = tile_screen(tilemgr);
		nr = tile_rows(tilemgr);
		nc = tile_cols(tilemgr);
	}
	sel_finish(scr, nr, nc);
	scrollback_leave();
}

/*
 * Prepare the scrollback render target with the correct view and
 * switch the window's active target so the compositor picks it up.
 *
 * offset 0 = live view (same as normal render)
 * offset N = scrolled back N lines from live
 */
static void
scrollback_prepare(void)
{
	struct client_window *cw;
	struct vt_buf *primary, *scratch;
	int rows, sb_lines, vis_rows, total_lines;
	int top;

	cw = scrollback_cwin();
	if (!cw || !cw->vt)
		return;

	primary = cw->vt->targets[VT_TARGET_PRIMARY];
	scratch = cw->vt->targets[VT_TARGET_SCROLLBACK];
	if (!primary || !scratch)
		return;

	vis_rows = vt_buf_rows(primary);
	rows = vt_buf_rows(scratch);
	sb_lines = vt_buf_scrollback_lines(primary);
	total_lines = sb_lines + vis_rows;

	/* clamp offset */
	if (scrollback_offset > total_lines - rows)
		scrollback_offset = total_lines - rows;
	if (scrollback_offset < 0)
		scrollback_offset = 0;

	/* top line in the virtual [scrollback][visible] history */
	top = total_lines - scrollback_offset - rows;
	if (top < 0)
		top = 0;

	/* blit history rows into the scratch buffer */
	vt_buf_copy_scrollback(scratch, primary, 0, top, rows);

	/* point the compositor at the scratch buffer */
	vt_state_set_target(cw->vt, VT_TARGET_SCROLLBACK);

	/* update scrollbar position in turbo mode */
	if (client_mode == CLIENT_MODE_TURBO && wmgr) {
		int max_off = total_lines - vis_rows;
		float pos, len;

		if (max_off > 0)
			pos = 1.0f - (float)scrollback_offset / (float)max_off;
		else
			pos = 1.0f;
		len = (total_lines > 0) ?
		    (float)vis_rows / (float)total_lines : 1.0f;
		wm_set_scroll(wmgr, scrollback_win_id, pos, len);
	}
}

/* update scrollback taskbar variables and render via the taskbar */
static void
scrollback_taskbar_render(void)
{
	struct client_window *cw;
	struct vt_buf *primary;
	struct taskbar *saved;
	char tmp[16];
	int total;

	if (!taskbar_visible || !scrollback_sb)
		return;

	cw = scrollback_cwin();
	total = 0;
	if (cw && cw->vt) {
		primary = cw->vt->targets[VT_TARGET_PRIMARY];
		total = vt_buf_scrollback_lines(primary) +
		    vt_buf_rows(primary);
	}

	snprintf(tmp, sizeof(tmp), "%d", scrollback_offset);
	taskbar_set(scrollback_sb, "offset", tmp);
	snprintf(tmp, sizeof(tmp), "%d", total);
	taskbar_set(scrollback_sb, "total", tmp);

	/* temporarily swap the active taskbar */
	saved = taskbar;
	taskbar = scrollback_sb;
	render_taskbar(STDOUT_FILENO,
	    content_rows + 1, content_cols);
	taskbar = saved;
}

/*
 * Deferred rendering: event handlers set need_render / need_taskbar
 * flags instead of calling render functions directly.  flush_render()
 * is called once per main-loop iteration, just before blocking in poll.
 * This batches multiple events (e.g. several IPC_MSG_OUTPUT messages
 * ready on the same poll cycle) into a single render pass.
 */
static void
flush_render(void)
{
	int did_render = 0;

	/* refresh MRU order from the live focus every iteration, so all
	 * focus paths are captured without each calling in explicitly. */
	mru_note_focus();

	/* same reason: publish what we are looking at from one place
	 * rather than from every path that can change it */
	mirror_publish();

	if (!need_render && !need_taskbar)
		return;

	/* Hold the backdrop static while a modal overlay (prefix menu,
	 * command palette, color picker) is visible.  Repainting it would
	 * flush app output over the overlay, which then redraws on top; when
	 * the underlying window updates rapidly (a spinner, a full-screen
	 * app) that reads as the overlay strobing.  The VT is still fed by
	 * the IPC handler, and closing the overlay triggers a full repaint,
	 * so no output is lost, only deferred. */
	if (overlay_visible) {
		need_render = 0;
		need_taskbar = 0;
		return;
	}

	if (need_render) {
		if (scrollback_mode)
			scrollback_prepare();
		if (turbo_need_full || tile_need_full) {
			taskbar_invalidate();
			need_taskbar = 1;
		}
		if (client_mode == CLIENT_MODE_TURBO)
			turbo_render();
		else
			tiled_render();
		need_render = 0;
		did_render = 1;
	}

	/* sync terminal modes from focused VT */
	if (vt && !scrollback_mode) {
		sync_terminal_modes(vt->modes);
		sync_cursor_shape(vt->cursor_shape);
		sync_keyboard_proto(vt);
	}

	if (need_taskbar) {
		/* the command line, then a notice, occupy the taskbar row */
		if (cmdline_visible) {
			cmdline_render();
		} else if (notice_msg[0]) {
			notice_render();
		} else if (taskbar_visible) {
			if (scrollback_mode)
				scrollback_taskbar_render();
			else {
				/* highlight the tab for the live focus: focus
				 * can change after mconn_sync_winlist stamped
				 * the winlist (window add/close), so drive the
				 * highlight from watched_id here. */
				win_list_set_active(watching ? watched_id : 0);
				render_taskbar(STDOUT_FILENO,
				    content_rows + 1, content_cols);
			}
		}
		need_taskbar = 0;
	}

	if (overlay_visible)
		overlay_render();

	if (did_render) {
		int crow = 0, ccol = 0, cvis = 0;

		if (cmdline_visible) {
			/* keep the prompt intact and the caret on it */
			cmdline_render();
			crow = cmdline_row();
			ccol = 1 + (int)cmd_len;
			cvis = 1;
		} else if (notice_msg[0]) {
			/* a repaint erased the notice row; redraw it and
			 * leave the caret where the application wants it */
			notice_render();
			if (client_mode == CLIENT_MODE_TURBO)
				turbo_cursor(&crow, &ccol, &cvis);
			else if (tilemgr)
				tile_cursor(tilemgr, &crow, &ccol, &cvis);
		} else if (scrollback_mode) {
			/* show the copy cursor instead of the app cursor */
			crow = copy_cur_row;
			ccol = copy_cur_col;
			cvis = 1;
		} else if (client_mode == CLIENT_MODE_TURBO) {
			turbo_cursor(&crow, &ccol, &cvis);
		} else if (tilemgr) {
			tile_cursor(tilemgr, &crow, &ccol, &cvis);
		}
		/* what is cropped away includes, sometimes, the cursor.
		 * drawing it at a clamped position would point at the wrong
		 * character, and this client cannot type anyway. */
		if (view_clipped())
			cvis = 0;
		render_move_cursor(renderer, STDOUT_FILENO, crow, ccol);
		set_cursor_vis(cvis);
		tio_flush(STDOUT_FILENO);
	}
}

/* resize callback: resize each pane's VT + tell mserver */
static void
tiled_resize_pane_cb(uint32_t window_id, int w, int h, void *arg)
{
	struct client_window *cw;
	struct mconn *mc;

	(void)arg;

	/* A client that opted out of deciding the window size must leave
	 * its replica at the size the window actually is. Shrinking the
	 * replica to the pane would put the server's output in the wrong
	 * columns; the compositor crops instead, which shows less but
	 * shows it correctly. */
	if (client_attach_flags & IPC_ATTACH_F_SIZE_OBSERVE)
		return;

	cw = cwin_find(window_id);
	if (cw)
		vt_state_resize(cw->vt, h, w);

	mc = mconn_find_by_pid((pid_t)window_id);
	if (mc)
		mconn_ipc_send_size(mc, IPC_MSG_WIN_RESIZE, h, w);
}

/* resize a single window's VT to the geometry of the pane it currently
 * occupies.  call after swapping a window into the focused pane so a
 * buffer carried over from turbo mode (often taller than the terminal)
 * is shrunk to fit instead of leaving the live content below the pane. */
static void
screen_fit_window(uint32_t id)
{
	int w, h;

	if (tile_pane_geometry(tilemgr, id, NULL, NULL, &w, &h) == 0)
		tiled_resize_pane_cb(id, w, h, NULL);
}

/* enforce the screen-mode sizing policy: every window fits the area
 * screen mode controls.  windows shown in a pane already get their pane
 * size from tile_each_pane(); resize any remaining off-screen window to
 * the full content area so it is never larger than the terminal. */
static void
screen_fit_all_windows(void)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		if (tile_pane_geometry(tilemgr, cwins[i].id,
		    NULL, NULL, NULL, NULL) == 0)
			continue;	/* sized by tile_each_pane */
		tiled_resize_pane_cb(cwins[i].id, content_cols,
		    content_rows, NULL);
	}
}

/* a visible selection belongs to the window it was made in and is
 * pinned to screen coordinates.  drop it when the foreground window is
 * about to change so it does not linger over another window's content. */
static void
sel_clear_on_focus_change(uint32_t new_id)
{
	if (new_id != watched_id && sel_active()) {
		sel_clear();
		turbo_need_full = 1;
		tile_need_full = 1;
		need_render = 1;
	}

	/* a PASTE_BEGIN with no matching PASTE_END (e.g. the window that
	 * started the paste lost focus, was closed, or the terminating
	 * marker was lost) must not permanently divert the prefix key to
	 * a different window's child process. */
	if (new_id != watched_id)
		paste_cancel();
}

/* sync watched_id / watching / vt globals from tilemgr's focused pane.
 * these globals are used by other files (prefix_menu.c, picker.c, etc.)
 * but tilemgr is the source of truth for focus. */
static void
tile_sync_focus(void)
{
	uint32_t id = tile_focused_id(tilemgr);
	struct client_window *cw;

	if (id) {
		sel_clear_on_focus_change(id);
		watched_id = id;
		watching = 1;
		cw = cwin_find(id);
		if (cw)
			vt = cw->vt;
	}
}

struct pane_id_list {
	uint32_t ids[CLIENT_WIN_MAX];
	int n;
};

/* tile_each_pane callback: collect pane window ids so the caller can
 * mutate the tree without iterating over it */
static void
screen_collect_pane_cb(uint32_t window_id, int w, int h, void *arg)
{
	struct pane_id_list *p = arg;

	(void)w;
	(void)h;
	if (p->n < CLIENT_WIN_MAX)
		p->ids[p->n++] = window_id;
}

/* re-bind every pane to its window's live VT, and repair panes whose
 * window is gone.  a pane with no VT composites as a blank area that no
 * amount of repainting can fill, so redisplay has to be able to recover
 * from one. */
static void
screen_repair_panes(void)
{
	struct pane_id_list panes;
	int i;

	if (!tilemgr)
		return;

	panes.n = 0;
	tile_each_pane(tilemgr, screen_collect_pane_cb, &panes);

	for (i = 0; i < panes.n; i++) {
		struct client_window *cw = cwin_find(panes.ids[i]);

		if (cw) {
			tile_set_window(tilemgr, panes.ids[i],
			    panes.ids[i], cw->vt);
			continue;
		}

		/* the window is gone: drop the pane, or -- if it is the
		 * only one -- show a live window in it instead */
		if (tile_close(tilemgr, panes.ids[i]) == 0)
			continue;
		cw = cwin_find(watched_id);
		if (!cw && cwin_count > 0)
			cw = &cwins[0];
		if (cw)
			tile_set_window(tilemgr, panes.ids[i],
			    cw->id, cw->vt);
	}

	tile_each_pane(tilemgr, tiled_resize_pane_cb, NULL);
	tile_sync_focus();
}

/* sync watched_id / watching / vt globals from wmgr's focused window.
 * analogous to tile_sync_focus() -- wmgr is the source of truth for
 * turbo mode focus, and these globals must track it for the taskbar
 * line, keybinds title, and window list formatting. */
static void
turbo_sync_focus(void)
{
	uint32_t id;
	struct client_window *cw;

	if (turbo_focused_id(&id)) {
		if (scrollback_mode && id != scrollback_win_id)
			scrollback_leave();
		sel_clear_on_focus_change(id);
		watched_id = id;
		watching = 1;
		cw = cwin_find(id);
		if (cw)
			vt = cw->vt;
	}
}

/* resize a window's VT and PTY to match its current wm geometry.
 * call after wm_toggle_maximize or any direct geometry change. */
static void
turbo_sync_size(uint32_t id)
{
	struct wm_window *win;
	struct client_window *cw;
	struct mconn *mc;

	win = wm_find(wmgr, id);
	if (!win)
		return;
	cw = cwin_find(id);
	if (cw)
		vt_state_resize(cw->vt, win->h, win->w);
	mc = mconn_find_by_pid((pid_t)id);
	if (mc)
		mconn_ipc_send_size(mc, IPC_MSG_WIN_RESIZE,
		    win->h, win->w);
}

/* send OSC 2 to set the host terminal's title bar */
static void
sync_host_title(const char *title)
{
	char buf[256];
	int len;

	/* Minimal mode has no taskbar to carry the presence marker, so the
	 * terminal title carries it instead: there has to be somewhere
	 * that says the session is being watched. */
	const char *shared = (share_marker[0] && !taskbar_visible)
	    ? " [shared]" : "";
	/* a viewer sees the same session as the writer, so it gets the same
	 * title, marked so a glance at the window list tells the roles apart */
	const char *viewing = client_role == IPC_ROLE_VIEW ? " [viewing]" : "";

	if (title && title[0])
		len = snprintf(buf, sizeof(buf),
		    "\033]2;lumi - %s:%s%s%s\033\\",
		    session_name ? session_name : "", title, viewing,
		    shared);
	else
		len = snprintf(buf, sizeof(buf),
		    "\033]2;lumi - %s%s%s\033\\",
		    session_name ? session_name : "", viewing, shared);
	if (len > 0 && len < (int)sizeof(buf)) {
		tio_write(STDOUT_FILENO, buf, (size_t)len);
		tio_flush(STDOUT_FILENO);
	}
}

/* reset host terminal title (empty OSC 2 restores default) */
static void
reset_host_title(void)
{
	tio_write(STDOUT_FILENO, "\033]2;\033\\", 6);
	tio_flush(STDOUT_FILENO);
}

/* sync the keybinds title context from the focused window's title.
 * called after focus changes so state-dependent bindings activate. */
static void
sync_keybinds_title(void)
{
	struct mconn *mc;

	if (!watching) {
		keys_set_title(keybinds, NULL);
		sync_host_title(NULL);
		return;
	}
	mc = mconn_find_by_pid((pid_t)watched_id);
	keys_set_title(keybinds, mc ? mc->title : NULL);
	sync_host_title(mc ? mc->title : NULL);
}

/* propagate VT title changes to mconn + wm_window immediately,
 * avoiding the round-trip through the sessdir filesystem. */
static void
sync_vt_title(uint32_t win_id, struct vt_state *st)
{
	struct mconn *mc;
	const char *vt_title;
	size_t len;

	if (!st)
		return;
	mc = mconn_find_by_pid((pid_t)win_id);
	if (!mc)
		return;

	vt_title = vt_state_title(st);
	if (!vt_title)
		vt_title = "";
	/* a :title override, when set, replaces the program's title */
	vt_title = cwin_effective_title(cwin_find(win_id), vt_title);
	/* a window whose program sets no title keeps the name it was
	 * discovered under.  without this, the first output after an
	 * attach replaces the tab label with an empty string, and the
	 * window list shows bare numbers until something sets a title. */
	if (!vt_title[0])
		vt_title = mc->deftitle;

	if (strcmp(mc->title, vt_title) == 0)
		return;

	len = utf8_trunc(vt_title, sizeof(mc->title));
	memcpy(mc->title, vt_title, len);
	mc->title[len] = '\0';

	if (client_mode == CLIENT_MODE_TURBO && wmgr)
		wm_set_title(wmgr, win_id, vt_title);

	win_list_set_title(win_id, vt_title);
	win_list_format_taskbar();

	if (watching && win_id == watched_id)
		sync_keybinds_title();
}

/* sync wm windows with cwin list: add/remove wm windows to match */
static void
turbo_sync_windows(void)
{
	int i, n;

	n = win_list_count();

	/* add wm windows for cwins that don't have one */
	for (i = 0; i < n; i++) {
		uint32_t id = win_list_pid_at(i);
		struct client_window *cw = cwin_find(id);

		if (!cw)
			continue;
		if (wm_find(wmgr, id))
			continue;

		/* cascade new windows across the screen */
		{
			int w = content_cols / 2;
			int h = content_rows / 2;

			if (w < WM_MIN_WIDTH)
				w = WM_MIN_WIDTH;
			if (h < WM_MIN_HEIGHT)
				h = WM_MIN_HEIGHT;
			wm_add(wmgr, id, cw->vt,
			    cascade_x, cascade_y, w, h);
			wm_set_title(wmgr, id, win_list_title_at(i));

			/* resize client VT and server PTY to match */
			vt_state_resize(cw->vt, h, w);
			{
				struct mconn *smc;

				smc = mconn_find_by_pid((pid_t)id);
				if (smc)
					mconn_ipc_send_size(smc,
					    IPC_MSG_WIN_RESIZE, h, w);
			}

			cascade_x += TURBO_CASCADE_DX;
			cascade_y += TURBO_CASCADE_DY;
			/* wrap cascade */
			if (cascade_x + w + 2 > content_cols)
				cascade_x = 2;
			if (cascade_y + h + 2 > content_rows)
				cascade_y = 2;
		}
	}

	/* remove wm windows that no longer exist on server */
	for (i = wm_count(wmgr) - 1; i >= 0; i--) {
		struct wm_window *win = wm_window_at(wmgr, i);
		int j, found = 0;

		if (!win)
			continue;
		for (j = 0; j < n; j++) {
			if (win_list_pid_at(j) == win->id) {
				found = 1;
				break;
			}
		}
		if (!found)
			wm_remove(wmgr, win->id);
	}

	/* update titles */
	for (i = 0; i < n; i++) {
		uint32_t id = win_list_pid_at(i);
		struct wm_window *win = wm_find(wmgr, id);

		if (win)
			wm_set_title(wmgr, id, win_list_title_at(i));
	}
}

/* the session's window-number slot map from the state file: nums[n] is
 * the server pid of window number n, 0 a spare number. a saved layout
 * names windows by these numbers. returns the slot count, 0 on error. */
static int
layout_get_nums(const char *session, pid_t *nums, int max)
{
	struct sessdir_state *st;
	int n;

	st = sessdir_state_open(session);
	if (!st)
		return 0;
	n = sessdir_state_nums(st, nums, max);
	sessdir_state_close(st);
	return (n > 0) ? n : 0;
}

/* the stable window number of a server pid in a slot map, or -1 */
static int
layout_num_of(const pid_t *nums, int nnums, uint32_t id)
{
	int i;

	for (i = 0; i < nnums; i++)
		if (nums[i] != 0 && (uint32_t)nums[i] == id)
			return i;
	return -1;
}

/* the server pid holding window number num in a slot map, or 0 when the
 * number is out of range or spare (its window has exited) */
static uint32_t
layout_pid_of(const pid_t *nums, int nnums, int num)
{
	if (num < 0 || num >= nnums)
		return 0;
	return (uint32_t)nums[num];
}

/* apply turbo layout: reposition wm windows from saved geometry.
 * call after turbo_sync_windows() has created the wm windows. */
static void
turbo_apply_layout(const char *session)
{
	struct sessdir_turbo_layout layout;
	pid_t nums[SESSDIR_LAYOUT_MAX_WINS];
	int nnums, i;

	if (sessdir_layout_load_turbo(session, &layout) < 0)
		return;

	nnums = layout_get_nums(session, nums, SESSDIR_LAYOUT_MAX_WINS);
	if (nnums == 0)
		return;

	for (i = 0; i < layout.nwins; i++) {
		struct wm_window *win;
		struct client_window *cw;
		uint32_t id;

		if (!layout.wins[i].valid)
			continue;
		/* a number whose window has exited is simply skipped */
		id = layout_pid_of(nums, nnums, i);
		win = id ? wm_find(wmgr, id) : NULL;
		if (!win)
			continue;

		wm_move(wmgr, win->id, layout.wins[i].x, layout.wins[i].y);
		/* resize via wm_find and direct field update, then
		 * resize the VT and notify the mserver */
		win->w = layout.wins[i].w;
		win->h = layout.wins[i].h;
		cw = cwin_find(win->id);
		if (cw) {
			vt_state_resize(cw->vt, win->h, win->w);
			{
				struct mconn *smc;

				smc = mconn_find_by_pid((pid_t)win->id);
				if (smc)
					mconn_ipc_send_size(smc,
					    IPC_MSG_WIN_RESIZE,
					    win->h, win->w);
			}
		}
	}

	/* apply saved focus, if that window is still here */
	if (layout_pid_of(nums, nnums, layout.focus) != 0 &&
	    wm_find(wmgr, layout_pid_of(nums, nnums, layout.focus))) {
		uint32_t fid = layout_pid_of(nums, nnums, layout.focus);

		wm_focus(wmgr, fid);
		watched_id = fid;
		watching = 1;
		{
			struct client_window *cw;

			cw = cwin_find(fid);
			if (cw)
				vt = cw->vt;
		}
	}
}

/* recursively free a tile_node tree that has not been handed to a
 * tile manager yet (tile_import_tree takes ownership on success). */
static void
screen_tile_tree_free(struct tile_node *tn)
{
	if (!tn)
		return;
	screen_tile_tree_free(tn->a);
	screen_tile_tree_free(tn->b);
	free(tn);
}

/* recursively convert sessdir_tree_node to tile_node.
 *
 * a leaf that cannot be resolved to a live window is rejected rather
 * than imported as an empty pane: an empty pane has no VT, so it
 * composites as a blank area that no refresh or repaint can fill, and
 * saving that layout again writes the same unresolvable leaf back out.
 * a split that loses one side collapses to the other, the way closing
 * that pane would have, so a window exiting between detach and attach
 * costs only its own pane.  a layout with nothing left to show returns
 * NULL, and the caller falls back to a single pane holding the
 * session's foreground window. */
static struct tile_node *
screen_build_tile_tree(const struct sessdir_tree_node *sn,
    const pid_t *nums, int nnums,
    struct client_window *(*find_cw)(uint32_t))
{
	struct tile_node *tn;

	if (!sn)
		return NULL;

	if (sn->type == SESSDIR_TREE_LEAF) {
		uint32_t id;
		struct client_window *cw;

		id = layout_pid_of(nums, nnums, sn->win_num);
		cw = id ? find_cw(id) : NULL;
		if (!cw)
			return NULL;

		tn = xcalloc(1, sizeof(*tn));
		tn->type = TILE_LEAF;
		tn->window_id = id;
		tn->vt = cw->vt;
		return tn;
	}

	tn = xcalloc(1, sizeof(*tn));
	tn->type = (sn->type == SESSDIR_TREE_SPLIT_H)
	    ? TILE_SPLIT_H : TILE_SPLIT_V;
	tn->split_pos = sn->split_pos;
	tn->a = screen_build_tile_tree(sn->a, nums, nnums, find_cw);
	tn->b = screen_build_tile_tree(sn->b, nums, nnums, find_cw);

	if (!tn->a || !tn->b) {
		/* collapse the split onto whichever side survived */
		struct tile_node *keep = tn->a ? tn->a : tn->b;

		free(tn);
		return keep;
	}
	return tn;
}

/* tile_each_pane callback: record the first pane's window id */
static void
screen_first_pane_cb(uint32_t window_id, int w, int h, void *arg)
{
	uint32_t *out = arg;

	(void)w;
	(void)h;
	if (*out == 0)
		*out = window_id;
}

/* apply screen layout: build tile tree from saved splits.
 * returns 0 on success, -1 to fall back to default single-pane. */
static int
screen_apply_layout(const char *session)
{
	struct sessdir_screen_layout layout;
	pid_t nums[SESSDIR_LAYOUT_MAX_WINS];
	int nnums;
	struct tile_node *root;
	int made_new;

	if (sessdir_layout_load_screen(session, &layout) < 0)
		return -1;

	nnums = layout_get_nums(session, nums, SESSDIR_LAYOUT_MAX_WINS);
	if (nnums == 0) {
		sessdir_tree_free(layout.root);
		return -1;
	}

	root = screen_build_tile_tree(layout.root, nums, nnums, cwin_find);
	sessdir_tree_free(layout.root);

	if (!root)
		return -1;

	/* Reuse an existing manager rather than replacing it: tile_new()
	 * unconditionally here would abandon whatever tilemgr already
	 * pointed to -- its screen/prev_screen/row_dirty buffers and its
	 * whole tree, none of which tile_free(tilemgr) at exit ever sees
	 * again once the pointer is overwritten. This was reachable only
	 * from a call site that never had an existing tilemgr to lose
	 * before mirror_apply_layout() (13-d) started calling this for a
	 * shared-display writer that already has one. tile_import_tree()
	 * already frees the previous tree via node_free(t->root) before
	 * replacing it, so reusing the struct is enough. */
	made_new = !tilemgr;
	if (made_new)
		tilemgr = tile_new(content_rows, content_cols);
	if (tile_import_tree(tilemgr, root) < 0) {
		/* root was not consumed on error -- free it */
		screen_tile_tree_free(root);
		/* only tear down a manager this call created; one that
		 * already existed and simply rejected this import keeps
		 * showing whatever it had before */
		if (made_new) {
			tile_free(tilemgr);
			tilemgr = NULL;
		}
		return -1;
	}

	/* apply the saved focus, then read back what took effect.
	 * tile_focus() ignores an id that is not a pane in this tree, so
	 * a stale saved number would otherwise leave the client watching
	 * (and the taskbar highlighting) a window that no pane shows. */
	if (layout_pid_of(nums, nnums, layout.focus) != 0)
		tile_focus(tilemgr, layout_pid_of(nums, nnums, layout.focus));
	if (tile_focused_id(tilemgr) == 0) {
		uint32_t first = 0;

		tile_each_pane(tilemgr, screen_first_pane_cb, &first);
		tile_focus(tilemgr, first);
	}
	{
		uint32_t fid = tile_focused_id(tilemgr);
		struct client_window *cw = cwin_find(fid);

		if (cw) {
			watched_id = fid;
			watching = 1;
			vt = cw->vt;
		}
	}

	return 0;
}

/* save current turbo layout to session directory */
static void
turbo_save_layout(const char *session)
{
	struct sessdir_turbo_layout layout;
	pid_t nums[SESSDIR_LAYOUT_MAX_WINS];
	int nnums, i;

	nnums = layout_get_nums(session, nums, SESSDIR_LAYOUT_MAX_WINS);
	if (nnums == 0)
		return;

	memset(&layout, 0, sizeof(layout));
	layout.focus = -1;

	/* one slot per window number; a spare number stays invalid */
	for (i = 0; i < nnums; i++) {
		struct wm_window *win;

		win = nums[i] ? wm_find(wmgr, (uint32_t)nums[i]) : NULL;
		if (!win)
			continue;
		layout.wins[i].x = win->x;
		layout.wins[i].y = win->y;
		layout.wins[i].w = win->w;
		layout.wins[i].h = win->h;
		layout.wins[i].valid = 1;
		if (i >= layout.nwins)
			layout.nwins = i + 1;
		if (win->focused)
			layout.focus = i;
	}

	sessdir_layout_save_turbo(session, &layout);
}

/* recursively convert tile_node to sessdir_tree_node.
 *
 * a pane holding a window that has no window number (an empty pane, or
 * one whose window has exited) cannot be described, and a leaf saved
 * with number -1 would restore as a blank pane on the next attach.
 * return NULL for such a pane so the layout is saved without a tree
 * instead. */
static struct sessdir_tree_node *
screen_export_tree(const struct tile_node *tn,
    const pid_t *nums, int nnums)
{
	struct sessdir_tree_node *sn;

	if (!tn)
		return NULL;

	if (tn->type == TILE_LEAF) {
		int num = layout_num_of(nums, nnums, tn->window_id);

		if (num < 0)
			return NULL;

		sn = xcalloc(1, sizeof(*sn));
		sn->type = SESSDIR_TREE_LEAF;
		sn->win_num = num;
		return sn;
	}

	sn = xcalloc(1, sizeof(*sn));
	sn->type = (tn->type == TILE_SPLIT_H)
	    ? SESSDIR_TREE_SPLIT_H : SESSDIR_TREE_SPLIT_V;
	sn->split_pos = tn->split_pos;
	sn->a = screen_export_tree(tn->a, nums, nnums);
	sn->b = screen_export_tree(tn->b, nums, nnums);

	if (!sn->a || !sn->b) {
		/* one side is unrepresentable -- drop the whole split */
		sessdir_tree_free(sn);
		return NULL;
	}
	return sn;
}

/* save current screen layout to session directory */
static void
screen_save_layout(const char *session)
{
	struct sessdir_screen_layout layout;
	struct tile_node *root;
	pid_t nums[SESSDIR_LAYOUT_MAX_WINS];
	int nnums;

	if (!tilemgr)
		return;

	nnums = layout_get_nums(session, nums, SESSDIR_LAYOUT_MAX_WINS);
	if (nnums == 0)
		return;

	memset(&layout, 0, sizeof(layout));
	layout.focus = layout_num_of(nums, nnums, tile_focused_id(tilemgr));

	root = tile_root(tilemgr);
	layout.root = screen_export_tree(root, nums, nnums);

	sessdir_layout_save_screen(session, &layout);
	sessdir_tree_free(layout.root);
}

/* ---- per-window layout snapshot / restore ---- */

/* save each window's current turbo geometry into its win_layout */
static void
snapshot_turbo_layouts(void)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		struct wm_window *win;

		win = wm_find(wmgr, cwins[i].id);
		if (!win)
			continue;
		cwins[i].layout.mode = CLIENT_MODE_TURBO;
		cwins[i].layout.x = win->x;
		cwins[i].layout.y = win->y;
		cwins[i].layout.w = win->w;
		cwins[i].layout.h = win->h;
		cwins[i].layout.valid = 1;
	}
}

/* save each window's current tile pane geometry into its win_layout */
static void
snapshot_screen_layouts(void)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		int x, y, w, h;

		if (tile_pane_geometry(tilemgr, cwins[i].id,
		    &x, &y, &w, &h) < 0)
			continue;
		cwins[i].layout.mode = CLIENT_MODE_SCREEN;
		cwins[i].layout.x = x;
		cwins[i].layout.y = y;
		cwins[i].layout.w = w;
		cwins[i].layout.h = h;
		cwins[i].layout.valid = 1;
	}
}

/* swap layout <-> prev_layout for all windows */
static void
swap_layouts(void)
{
	int i;

	for (i = 0; i < cwin_count; i++) {
		struct win_layout tmp;

		tmp = cwins[i].layout;
		cwins[i].layout = cwins[i].prev_layout;
		cwins[i].prev_layout = tmp;
	}
}

/* restore a window's turbo position from its layout if it was
 * previously placed by turbo.  returns 1 if restored, 0 if not. */
static int
restore_turbo_win(struct client_window *cw)
{
	struct wm_window *win;

	if (!cw->layout.valid || cw->layout.mode != CLIENT_MODE_TURBO)
		return 0;

	win = wm_find(wmgr, cw->id);
	if (!win)
		return 0;

	wm_move(wmgr, cw->id, cw->layout.x, cw->layout.y);
	win->w = cw->layout.w;
	win->h = cw->layout.h;
	vt_state_resize(cw->vt, win->h, win->w);
	{
		struct mconn *mc;

		mc = mconn_find_by_pid((pid_t)cw->id);
		if (mc)
			mconn_ipc_send_size(mc, IPC_MSG_WIN_RESIZE,
			    win->h, win->w);
	}
	return 1;
}

/* toggle between turbo and screen modes at runtime */
static void
mode_toggle(void)
{
	if (client_mode == CLIENT_MODE_MINIMAL)
		return;

	if (client_mode == CLIENT_MODE_TURBO) {
		snapshot_turbo_layouts();
		turbo_save_layout(session_name);
		swap_layouts();

		client_mode = CLIENT_MODE_SCREEN;

		if (!tilemgr) {
			if (screen_apply_layout(session_name) < 0) {
				tilemgr = tile_new(content_rows,
				    content_cols);
				tile_set_window(tilemgr, 0,
				    watched_id, vt);
				tile_focus(tilemgr, watched_id);
			}
		} else {
			/* tile tree exists from a previous toggle;
			 * assign windows not already in the tree */
			int i;

			for (i = 0; i < cwin_count; i++) {
				if (tile_pane_geometry(tilemgr,
				    cwins[i].id,
				    NULL, NULL, NULL, NULL) == 0)
					continue;
				tile_set_window(tilemgr, 0,
				    cwins[i].id, cwins[i].vt);
			}
		}

		tile_resize(tilemgr, content_rows, content_cols);
		overlay_repaint_fn = tiled_repaint;
		tile_each_pane(tilemgr, tiled_resize_pane_cb, NULL);
		screen_fit_all_windows();
		tile_focus(tilemgr, watched_id);
		tile_sync_focus();
		tile_need_full = 1;
	} else {
		snapshot_screen_layouts();
		if (tilemgr)
			screen_save_layout(session_name);
		swap_layouts();

		client_mode = CLIENT_MODE_TURBO;

		if (!wmgr)
			wmgr = wm_new(content_rows, content_cols);
		else
			wm_resize(wmgr, content_rows, content_cols);

		turbo_sync_windows();

		/* restore previously saved turbo positions */
		{
			int i;

			for (i = 0; i < cwin_count; i++)
				restore_turbo_win(&cwins[i]);
		}

		overlay_repaint_fn = turbo_repaint;
		wm_focus(wmgr, watched_id);
		turbo_sync_focus();
		turbo_need_full = 1;
	}

	need_render = 1;
	need_taskbar = 1;
}

/* find the focused wm_window's ID, return via out_id.
 * returns 1 if found, 0 if no focused window. */
static int
turbo_focused_id(uint32_t *out_id)
{
	int i, n;

	n = wm_count(wmgr);
	for (i = 0; i < n; i++) {
		struct wm_window *win = wm_window_at(wmgr, i);

		if (win && win->focused) {
			if (out_id)
				*out_id = win->id;
			return 1;
		}
	}
	return 0;
}

/* ---- micro-server helpers (need turbo state) ---- */

/* refresh each connection's stable window number from session state.
 * windows keep their number across other windows closing; a closed
 * window's number becomes a spare and is not reused until a new window
 * is created. */
static void
mconn_refresh_nums(void)
{
	struct sessdir_state *st;
	pid_t nums[CLIENT_WIN_MAX];
	int nnums, i, j;

	for (i = 0; i < mconn_count; i++)
		mconns[i].num = -1;

	st = sessdir_state_open(session_name);
	if (!st)
		return;
	nnums = sessdir_state_nums(st, nums, CLIENT_WIN_MAX);
	sessdir_state_close(st);

	for (j = 0; j < nnums; j++) {
		if (nums[j] == 0)
			continue;
		for (i = 0; i < mconn_count; i++) {
			if ((pid_t)mconns[i].pid == nums[j]) {
				mconns[i].num = j;
				break;
			}
		}
	}
}

/* find the connection whose number is adjacent to `from` in direction
 * `dir` (>0 next higher, <0 next lower). spares are skipped. when `wrap`
 * is set and no candidate lies in the direction, wraps to the extreme at
 * the other end. returns the pid, or 0 if none. */
static uint32_t
mconn_adjacent_pid(int from, int dir, int wrap)
{
	uint32_t best_pid = 0, wrap_pid = 0;
	int best = -1, wend = -1, i;

	for (i = 0; i < mconn_count; i++) {
		int n = mconns[i].num;

		if (n < 0)
			continue;

		/* wrap-around extreme: smallest for next, largest for prev */
		if (wend < 0 || (dir > 0 ? n < wend : n > wend)) {
			wend = n;
			wrap_pid = (uint32_t)mconns[i].pid;
		}

		/* nearest candidate strictly in the requested direction */
		if (dir > 0 ? n > from : n < from) {
			if (best < 0 || (dir > 0 ? n < best : n > best)) {
				best = n;
				best_pid = (uint32_t)mconns[i].pid;
			}
		}
	}

	if (best >= 0)
		return best_pid;
	return wrap ? wrap_pid : 0;
}

/* swap the current window's stable number with the next lower (dir<0)
 * or next higher (dir>0) numbered window. does not wrap around. */
static void
micro_swap_num(int dir)
{
	struct sessdir_state *st;
	uint32_t other;
	int i, cur_num = -1;

	if (!watching || mconn_count == 0)
		return;

	mconn_refresh_nums();

	for (i = 0; i < mconn_count; i++) {
		if ((uint32_t)mconns[i].pid == watched_id) {
			cur_num = mconns[i].num;
			break;
		}
	}
	if (cur_num < 0)
		return;

	other = mconn_adjacent_pid(cur_num, dir, 0);
	if (other == 0 || other == watched_id)
		return;

	st = sessdir_state_open(session_name);
	if (st) {
		sessdir_state_swap_num(st, (pid_t)watched_id, (pid_t)other);
		sessdir_state_close(st);
	}

	mconn_sync_winlist();
	need_taskbar = 1;
}

/* renumber the current window to the stable number target.  if target is
 * taken the two windows swap numbers, otherwise the window moves into the
 * free slot.  returns 0 on success, -1 on error. */
static int
micro_set_num(int target)
{
	struct sessdir_state *st;
	int rc;

	if (!watching || mconn_count == 0)
		return -1;

	st = sessdir_state_open(session_name);
	if (!st)
		return -1;
	rc = sessdir_state_set_num(st, (pid_t)watched_id, target);
	sessdir_state_close(st);
	if (rc < 0)
		return -1;

	mconn_sync_winlist();
	need_taskbar = 1;
	return 0;
}

static void
mconn_sync_winlist(void)
{
	int i, k, ord[CLIENT_WIN_MAX], n = 0;

	mconn_refresh_nums();

	/* present windows in ascending stable-number order so the tab bar
	 * reads 0,1,2,... with gaps where numbers are spare; windows with
	 * no number yet sort to the end. */
	for (i = 0; i < mconn_count; i++)
		ord[n++] = i;
	for (i = 1; i < n; i++) {
		int t = ord[i], j = i - 1;
		int tn = mconns[t].num < 0 ? INT_MAX : mconns[t].num;

		while (j >= 0 &&
		    (mconns[ord[j]].num < 0 ? INT_MAX : mconns[ord[j]].num)
		    > tn) {
			ord[j + 1] = ord[j];
			j--;
		}
		ord[j + 1] = t;
	}

	win_list_clear();
	for (k = 0; k < n; k++) {
		struct client_window *cw;
		char *title;
		const char *use, *live;
		char label[140];

		i = ord[k];
		cw = cwin_find((uint32_t)mconns[i].pid);

		/* The client's live VT state is authoritative for the
		 * on-screen title and is at least as fresh as the sessdir
		 * file (the server writes the file from the same stream we
		 * parse, before forwarding it to us). Prefer it, and use the
		 * sessdir file only to seed a window we have not yet parsed a
		 * title for. Reading the stale file unconditionally here is
		 * what made switched-away tabs revert to old titles. */
		title = sessdir_read_file(session_name, mconns[i].pid,
		    "title");
		live = (cw && cw->vt) ? vt_state_title(cw->vt) : NULL;
		use = (live && live[0]) ? live : title;
		use = cwin_effective_title(cw, use);
		if (use) {
			size_t len = utf8_trunc(use,
			    sizeof(mconns[i].title));
			memcpy(mconns[i].title, use, len);
			mconns[i].title[len] = '\0';
		}
		free(title);
		snprintf(label, sizeof(label), "%s%s%s%s%s",
		    mconns[i].title,
		    (cw && cw->dead) ? " [dead]" : "",
		    (cw && cw->scroll_lock) ? " [scroll-lock]" : "",
		    (cw && cw->input_lock) ? " [input-lock]" : "",
		    (cw && cw->mouse_passthru) ? " [mouse-pass]" : "");
		win_list_add((uint32_t)(mconns[i].num < 0 ? 0 : mconns[i].num),
		    (uint32_t)mconns[i].pid, label,
		    watching && (uint32_t)mconns[i].pid == watched_id);
	}
	win_list_format_taskbar();
	sync_keybinds_title();
}

/* choose the window to focus at attach time: prefer the session's
 * recorded foreground window, then the first window in stable order,
 * then the first discovered connection. */
static uint32_t
mconn_initial_focus(void)
{
	struct sessdir_state *st;
	pid_t focus = 0;
	pid_t order[CLIENT_WIN_MAX];
	int norder = 0, i;

	st = sessdir_state_open(session_name);
	if (st) {
		focus = sessdir_state_focus(st);
		norder = sessdir_state_order(st, order, CLIENT_WIN_MAX);
		sessdir_state_close(st);
	}

	/* recorded foreground window, if still connected */
	if (focus > 0 && mconn_find_by_pid((pid_t)focus))
		return (uint32_t)focus;

	/* otherwise the first window in stable order that is connected */
	for (i = 0; i < norder; i++) {
		if (mconn_find_by_pid(order[i]))
			return (uint32_t)order[i];
	}

	/* fallback: first discovered connection */
	return (uint32_t)mconns[0].pid;
}

/* show a window in the currently focused tile pane, for the
 * "select window" family of actions (cycle, numeric select, and a
 * shared-display writer following another writer's published focus).
 *
 * a window already occupying its own pane must not be assigned into a
 * second one: with more than one pane visible, "select window X" only
 * ever means "move input focus to X's existing pane" when X is already
 * shown somewhere. tile_set_window()'s pane_id=0 case aside, calling it
 * here unconditionally would leave X's original pane untouched and
 * bind X into the previously-focused pane too -- two leaves sharing one
 * window_id, which tile_free() then double-frees on exit. confirmed via
 * ASAN as the exact mechanism behind a shared-display multi-writer
 * crash: this path fires from mirror_sync() following a published
 * focus for a window this process already has on screen. */
static void
tile_show_window(uint32_t id, struct vt_state *vt)
{
	if (tile_pane_geometry(tilemgr, id, NULL, NULL, NULL, NULL) == 0) {
		tile_focus(tilemgr, id);
		return;
	}

	{
		uint32_t old_id = tile_focused_id(tilemgr);

		tile_set_window(tilemgr, old_id, id, vt);
		tile_focus(tilemgr, id);
	}
}

/* cycle focus to next/prev mserver window.
 * dir > 0 = next, dir < 0 = prev. */
static void
micro_cycle_focus(int dir)
{
	int i, cur_num = -1, from;

	if (mconn_count == 0)
		return;

	mconn_refresh_nums();

	/* current window's stable number */
	if (watching) {
		for (i = 0; i < mconn_count; i++) {
			if ((uint32_t)mconns[i].pid == watched_id) {
				cur_num = mconns[i].num;
				break;
			}
		}
	}

	/* not watching: start past the appropriate extreme so the first
	 * window in the direction is chosen. */
	if (cur_num < 0)
		from = (dir > 0) ? -1 : INT_MAX;
	else
		from = cur_num;

	{
		uint32_t next = mconn_adjacent_pid(from, dir, 1);

		if (next == 0)
			return;
		sel_clear_on_focus_change(next);
		watched_id = next;
	}
	watching = 1;

	{
		struct client_window *cw = cwin_find(watched_id);

		if (cw)
			vt = cw->vt;
	}

	if (client_mode == CLIENT_MODE_TURBO) {
		wm_unminimize(wmgr, watched_id);
		wm_focus(wmgr, watched_id);
	} else {
		tile_show_window(watched_id, vt);
		screen_fit_window(watched_id);
		tile_need_full = 1;
	}
	need_render = 1;
	need_taskbar = 1;
	sync_keybinds_title();

	mconn_sync_winlist();
}

/* select a window by ID (from picker or numeric select).
 * looks up the mconn by pid; does nothing if not found. */
void
micro_select_window(uint32_t id)
{
	struct mconn *mc;
	struct client_window *cw;

	mc = mconn_find_by_pid((pid_t)id);
	if (!mc)
		return;

	sel_clear_on_focus_change(id);
	watched_id = id;
	watching = 1;

	cw = cwin_find(id);
	if (cw)
		vt = cw->vt;

	if (client_mode == CLIENT_MODE_TURBO) {
		wm_unminimize(wmgr, id);
		wm_focus(wmgr, id);
	} else {
		tile_show_window(id, vt);
		screen_fit_window(id);
		tile_need_full = 1;
	}
	need_render = 1;
	need_taskbar = 1;
	sync_keybinds_title();

	mconn_sync_winlist();
}

/* ---- command input line (Ctrl-A :) ---- */

/* 0-based screen row where the command line and taskbar sit. */
static int
cmdline_row(void)
{
	return taskbar_visible ? content_rows : content_rows - 1;
}

/* draw the prompt line: ':' + input (or the result message) at the
 * bottom row, clearing the rest of the line. */
static void
cmdline_render(void)
{
	const char *body = cmd_msg[0] ? cmd_msg : cmd_buf;
	char lead = cmd_msg[0] ? ' ' : ':';

	/* The raw tio_write() calls below advance the terminal cursor
	 * without the renderer knowing, so its tracked position is stale
	 * by the time we return.  Invalidate first, otherwise a second
	 * cmdline_render() in the same frame finds the tracked position
	 * already at (row, 0), skips the move, and redraws the prompt at
	 * the wrong column -- showing the text twice. */
	render_invalidate_cursor(renderer);
	render_move_cursor(renderer, STDOUT_FILENO, cmdline_row(), 0);
	tio_write(STDOUT_FILENO, "\033[0m", 4);
	tio_write(STDOUT_FILENO, &lead, 1);
	if (body[0])
		tio_write(STDOUT_FILENO, body, strlen(body));
	tio_write(STDOUT_FILENO, "\033[K", 3);
	tio_flush(STDOUT_FILENO);
}

/* ---- transient notice line ---- */

#define NOTICE_MS	3000

static int notice_timer_id = -1;

/* draw the notice in reverse video on the row the command line uses */
static void
notice_render(void)
{
	render_invalidate_cursor(renderer);
	render_move_cursor(renderer, STDOUT_FILENO, cmdline_row(), 0);
	tio_write(STDOUT_FILENO, "\033[7m ", 5);
	tio_write(STDOUT_FILENO, notice_msg, strlen(notice_msg));
	tio_write(STDOUT_FILENO, " \033[0m\033[K", 8);
	tio_flush(STDOUT_FILENO);
}

static void
notice_expire(struct iox_loop *lp, void *arg)
{
	(void)lp;
	(void)arg;

	notice_timer_id = -1;
	notice_msg[0] = '\0';
	/* the notice wrote over the taskbar row behind its back, so the
	 * taskbar's "nothing changed since last draw" check would skip the
	 * redraw and leave the notice on screen */
	taskbar_invalidate();
	need_render = 1;
	need_taskbar = 1;
}

/* Show a message for a few seconds.  The text may have come from another
 * client, so it is stripped of anything a terminal would act on before it
 * reaches the screen. */
static void
notice_show(const char *msg)
{
	str_sanitize(notice_msg, msg, sizeof(notice_msg));
	taskbar_invalidate();
	need_taskbar = 1;
	if (!ui_loop)
		return;			/* before the loop exists: no timer */
	if (notice_timer_id >= 0)
		iox_timer_remove(ui_loop, notice_timer_id);
	notice_timer_id = iox_timer_add(ui_loop, NOTICE_MS, notice_expire,
	    NULL);
}

/* A program rang the bell.  If its window is on screen the bell goes to
 * the outer terminal, which rings it however the user set it up; if the
 * window is hidden a notice names it instead, as GNU screen does, so a
 * long job finishing in another window is not missed.  Every attached
 * client gets this, since each parses the window's output itself. */
static void
window_bell(void *ctx)
{
	uint32_t id = (uint32_t)(uintptr_t)ctx;
	struct mconn *mc;
	char msg[64];
	int shown;

	if (client_mode == CLIENT_MODE_TURBO && wmgr) {
		struct wm_window *w = wm_find(wmgr, id);

		shown = w && !w->minimized;
	} else if (tilemgr) {
		shown = tile_pane_geometry(tilemgr, id, NULL, NULL, NULL,
		    NULL) == 0;
	} else {
		shown = watching && watched_id == id;
	}
	if (shown) {
		tio_write(STDOUT_FILENO, "\a", 1);
		return;
	}
	mc = mconn_find_by_pid((pid_t)id);
	if (mc && mc->num >= 0)
		snprintf(msg, sizeof(msg), "bell in window %d", mc->num);
	else
		snprintf(msg, sizeof(msg), "bell in a hidden window");
	notice_show(msg);
}

/* parse and run a submitted directive.  on success cmd_msg is left
 * empty (caller hides the line); on error cmd_msg holds a message and
 * the line stays open. */
static void
cmdline_execute(const char *line)
{
	char word[64];
	const char *p = line;
	size_t i;

	cmd_msg[0] = '\0';

	while (*p == ' ' || *p == '\t')
		p++;
	if (!*p)
		return;

	/* first word = directive */
	for (i = 0; *p && *p != ' ' && *p != '\t' && i < sizeof(word) - 1; i++)
		word[i] = *p++;
	word[i] = '\0';
	while (*p == ' ' || *p == '\t')
		p++;

	if (strcmp(word, "setenv") == 0 || strcmp(word, "unsetenv") == 0) {
		char var[128];
		int unset = (word[0] == 'u');

		for (i = 0; *p && *p != ' ' && *p != '\t' &&
		    i < sizeof(var) - 1; i++)
			var[i] = *p++;
		var[i] = '\0';
		if (!var[0]) {
			snprintf(cmd_msg, sizeof(cmd_msg),
			    "usage: %.40s VAR%s", word,
			    unset ? "" : " value");
			return;
		}
		if (unset) {
			unsetenv(var);
		} else {
			char val[320];
			size_t vlen;

			while (*p == ' ' || *p == '\t')
				p++;
			vlen = strlen(p);
			/* strip one layer of surrounding double quotes */
			if (vlen >= 2 && p[0] == '"' && p[vlen - 1] == '"') {
				p++;
				vlen -= 2;
			}
			if (vlen >= sizeof(val))
				vlen = sizeof(val) - 1;
			memcpy(val, p, vlen);
			val[vlen] = '\0';
			setenv(var, val, 1);
		}
		return;
	}

	if (strcmp(word, "title") == 0) {
		struct client_window *cw = cwin_focused();
		size_t tlen = strlen(p);

		if (!cw) {
			snprintf(cmd_msg, sizeof(cmd_msg), "no window");
			return;
		}
		if (tlen >= 2 && p[0] == '"' && p[tlen - 1] == '"') {
			p++;
			tlen -= 2;
		}
		if (tlen >= sizeof(cw->title_override))
			tlen = sizeof(cw->title_override) - 1;
		/* set a client-side override; an empty argument clears it so
		 * the program's live VT title shows through again. */
		memcpy(cw->title_override, p, tlen);
		cw->title_override[tlen] = '\0';
		sync_vt_title(cw->id, cw->vt);
		mconn_sync_winlist();
		return;
	}

	if (strcmp(word, "number") == 0 || strcmp(word, "renumber") == 0) {
		char *end;
		long target;

		if (!*p) {
			snprintf(cmd_msg, sizeof(cmd_msg),
			    "usage: %.20s N", word);
			return;
		}
		target = strtol(p, &end, 10);
		while (*end == ' ' || *end == '\t')
			end++;
		if (end == p || *end || target < 0) {
			snprintf(cmd_msg, sizeof(cmd_msg),
			    "invalid number: %.80s", p);
			return;
		}
		if (micro_set_num((int)target) < 0)
			snprintf(cmd_msg, sizeof(cmd_msg),
			    "cannot renumber to %ld", target);
		return;
	}

	snprintf(cmd_msg, sizeof(cmd_msg), "unknown command: %.90s", word);
}

static void
cmdline_hide(void)
{
	cmdline_visible = 0;
	cmd_buf[0] = '\0';
	cmd_len = 0;
	cmd_msg[0] = '\0';
	turbo_need_full = 1;
	tile_need_full = 1;
	need_render = 1;
	need_taskbar = 1;
}

static void
cmdline_show(void)
{
	cmdline_visible = 1;
	cmd_buf[0] = '\0';
	cmd_len = 0;
	cmd_msg[0] = '\0';
	cmdline_render();
	render_move_cursor(renderer, STDOUT_FILENO, cmdline_row(), 1);
	set_cursor_vis(1);
	tio_flush(STDOUT_FILENO);
}

static void
cmdline_input(const struct tkbd_seq *seq)
{
	/* a pending result/error message: any key dismisses or edits */
	if (cmd_msg[0]) {
		cmd_msg[0] = '\0';
		if (seq->key == TKBD_KEY_ESC || seq->key == TKBD_KEY_ENTER) {
			cmdline_hide();
			return;
		}
	}

	if (seq->key == TKBD_KEY_ESC) {
		cmdline_hide();
		return;
	}
	if (seq->key == TKBD_KEY_ENTER) {
		cmdline_execute(cmd_buf);
		if (!cmd_msg[0]) {
			cmdline_hide();
			return;
		}
		/* keep the line open to show the message */
		cmdline_render();
		set_cursor_vis(0);
		return;
	}
	if (seq->key == TKBD_KEY_BACKSPACE ||
	    seq->key == TKBD_KEY_BACKSPACE2) {
		/* drop one UTF-8 character (trailing continuation bytes) */
		while (cmd_len > 0 &&
		    (cmd_buf[cmd_len - 1] & 0xC0) == 0x80)
			cmd_len--;
		if (cmd_len > 0)
			cmd_len--;
		cmd_buf[cmd_len] = '\0';
	} else if (seq->len > 0 && (unsigned char)seq->data[0] >= 0x20 &&
	    (unsigned char)seq->data[0] != 0x7F) {
		/* append the raw bytes (handles UTF-8 input) */
		if (cmd_len + (size_t)seq->len < sizeof(cmd_buf)) {
			memcpy(cmd_buf + cmd_len, seq->data, (size_t)seq->len);
			cmd_len += (size_t)seq->len;
			cmd_buf[cmd_len] = '\0';
		}
	} else if (seq->ch != TKBD_CH_NONE && seq->ch >= 0x20 &&
	    seq->ch != 0x7F && !(seq->mod & (TKBD_MOD_CTRL | TKBD_MOD_ALT))) {
		/* no raw text byte: the character arrived as a key+modifier
		 * escape (kitty / modifyOtherKeys), which the outer terminal
		 * keeps sending while it mirrors a window that enabled the
		 * protocol.  Encode the codepoint and append it. */
		unsigned char utf[UTF8_MAX];
		int n = utf8_encode(utf, seq->ch);

		if (n > 0 && cmd_len + (size_t)n < sizeof(cmd_buf)) {
			memcpy(cmd_buf + cmd_len, utf, (size_t)n);
			cmd_len += (size_t)n;
			cmd_buf[cmd_len] = '\0';
		}
	} else {
		return;	/* ignore other control keys */
	}

	cmdline_render();
	render_move_cursor(renderer, STDOUT_FILENO, cmdline_row(),
	    1 + (int)cmd_len);
	set_cursor_vis(1);
	tio_flush(STDOUT_FILENO);
}

/* ---- action dispatch ---- */

static void sel_paste(void);

void
dispatch_action(struct iox_loop *loop, enum keys_action action)
{
	uint8_t prefix;

	switch (action) {
	case KEYS_ACTION_SEND_PREFIX:
		prefix = keys_get_prefix(keybinds);
		{
			struct mconn *mc = mconn_focused();
			struct client_window *cw = cwin_focused();

			if (mc && !(cw && cw->input_lock))
				mconn_ipc_send(mc, IPC_MSG_INPUT,
				    &prefix, 1);
		}
		break;
	case KEYS_ACTION_NEW_WINDOW:
		micro_spawn_window(loop, session_name);
		break;
	case KEYS_ACTION_NEXT_WINDOW:
		micro_cycle_focus(1);
		break;
	case KEYS_ACTION_PREV_WINDOW:
		micro_cycle_focus(-1);
		break;
	case KEYS_ACTION_LAST_WINDOW:
		{
			uint32_t prev = mru_prev();

			if (prev)
				micro_select_window(prev);
		}
		break;
	case KEYS_ACTION_SWAP_NUM_LOWER:
		micro_swap_num(-1);
		break;
	case KEYS_ACTION_SWAP_NUM_HIGHER:
		micro_swap_num(1);
		break;
	case KEYS_ACTION_SELECT_0:
	case KEYS_ACTION_SELECT_1:
	case KEYS_ACTION_SELECT_2:
	case KEYS_ACTION_SELECT_3:
	case KEYS_ACTION_SELECT_4:
	case KEYS_ACTION_SELECT_5:
	case KEYS_ACTION_SELECT_6:
	case KEYS_ACTION_SELECT_7:
	case KEYS_ACTION_SELECT_8:
	case KEYS_ACTION_SELECT_9:
		{
			int num = (int)(action - KEYS_ACTION_SELECT_0);
			int i;

			mconn_refresh_nums();
			for (i = 0; i < mconn_count; i++) {
				if (mconns[i].num == num) {
					micro_select_window(
					    (uint32_t)mconns[i].pid);
					break;
				}
			}
		}
		break;
	case KEYS_ACTION_KILL_WINDOW:
		{
			struct mconn *mc = mconn_focused();

			if (mc) {
				mconn_ipc_send_empty(mc, IPC_MSG_KILL);
			} else {
				/* dead window: remove directly */
				struct client_window *cw;

				cw = cwin_focused();
				if (cw && cw->dead)
					remove_window(loop, cw->id);
			}
		}
		break;
	case KEYS_ACTION_DETACH:
		mconn_disconnect_all(loop);
		iox_loop_stop(loop);
		break;
	case KEYS_ACTION_WINDOW_LIST:
		if (client_mode != CLIENT_MODE_MINIMAL)
			picker_show();
		break;
	case KEYS_ACTION_TASKBAR_TOGGLE:
		if (client_mode == CLIENT_MODE_MINIMAL)
			break;
		{
			struct winsize ws;

			if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0)
				break;
			taskbar_visible = !taskbar_visible;
			update_content_size(ws.ws_row, ws.ws_col);
			render_resize(renderer, content_rows,
			    content_cols);

			if (client_mode == CLIENT_MODE_TURBO) {
				wm_resize(wmgr, content_rows,
				    content_cols);
				for (int i = 0; i < wm_count(wmgr); i++) {
					struct wm_window *w;
					w = wm_window_at(wmgr, i);
					if (w && w->maximized) {
						w->x = 1;
						w->y = 1;
						w->w = content_cols - 2;
						w->h = content_rows - 2;
						turbo_sync_size(w->id);
					}
				}
				turbo_need_full = 1;
			} else {
				tile_resize(tilemgr,
				    content_rows, content_cols);
				tile_each_pane(tilemgr,
				    tiled_resize_pane_cb, NULL);
				tile_need_full = 1;
			}
			mconn_sync_winlist();
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_APPS_MENU:
		if (client_mode != CLIENT_MODE_MINIMAL)
			apps_menu_show();
		break;
	case KEYS_ACTION_SPLIT_H:
	case KEYS_ACTION_SPLIT_V:
		if (client_mode != CLIENT_MODE_SCREEN)
			break;
		layout_dirty = 1;	/* mirrors follow the layout file */
		{
			enum tile_split dir = (action == KEYS_ACTION_SPLIT_H)
			    ? TILE_SPLIT_H : TILE_SPLIT_V;

			{
				uint32_t fid = tile_focused_id(tilemgr);

				micro_spawn_window(loop, session_name);
				tile_split(tilemgr, fid, dir, 0, NULL);
				tile_each_pane(tilemgr,
				    tiled_resize_pane_cb, NULL);
				tile_need_full = 1;
				need_render = 1;
				need_taskbar = 1;
			}
		}
		break;
	case KEYS_ACTION_NEXT_PANE:
		if (tile_pane_count(tilemgr) > 1) {
			tile_focus_next(tilemgr);
			tile_sync_focus();
			tile_need_full = 1;
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_PREV_PANE:
		if (tile_pane_count(tilemgr) > 1) {
			tile_focus_prev(tilemgr);
			tile_sync_focus();
			tile_need_full = 1;
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_CLOSE_PANE:
		layout_dirty = 1;
		if (tile_pane_count(tilemgr) <= 1)
			break;	/* can't close the only pane */
		{
			uint32_t fid = tile_focused_id(tilemgr);

			tile_close(tilemgr, fid);
			tile_each_pane(tilemgr,
			    tiled_resize_pane_cb, NULL);
			tile_sync_focus();
			tile_need_full = 1;
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_RESIZE_PANE:
		layout_dirty = 1;
		if (tile_pane_count(tilemgr) > 1) {
			/* pane geometry is about to change under the
			 * selection; drop it */
			if (sel_active()) {
				sel_clear();
				tile_need_full = 1;
				need_render = 1;
			}
			resize_mode = 1;
		}
		break;
	case KEYS_ACTION_SCROLLBACK:
		if (!scrollback_mode)
			scrollback_enter();
		need_render = 1;
		need_taskbar = 1;
		break;
	case KEYS_ACTION_WINDOW_COLORS:
		if (client_mode == CLIENT_MODE_TURBO) {
			uint32_t fid;

			if (turbo_focused_id(&fid))
				color_picker_show(fid);
		}
		break;
	case KEYS_ACTION_MINIMIZE:
		layout_dirty = 1;
		if (client_mode == CLIENT_MODE_TURBO) {
			uint32_t fid;

			if (turbo_focused_id(&fid)) {
				wm_minimize(wmgr, fid);
				/* focus next visible window */
				micro_cycle_focus(1);
				need_render = 1;
				need_taskbar = 1;
			}
		}
		break;
	case KEYS_ACTION_MAXIMIZE:
		layout_dirty = 1;
		if (client_mode == CLIENT_MODE_TURBO) {
			uint32_t fid;

			if (turbo_focused_id(&fid)) {
				wm_toggle_maximize(wmgr, fid);
				turbo_sync_size(fid);
				need_render = 1;
			}
		}
		break;
	case KEYS_ACTION_SCROLL_LOCK:
		{
			struct client_window *cw;
			struct mconn *mc;

			cw = cwin_focused();
			if (!cw || cw->dead)
				break;
			cw->scroll_lock = !cw->scroll_lock;
			mc = mconn_focused();
			if (mc) {
				uint8_t pause = cw->scroll_lock ? 1 : 0;

				mconn_ipc_send(mc, IPC_MSG_FLOW_CTRL,
				    &pause, 1);
			}
			if (client_mode == CLIENT_MODE_TURBO) {
				struct wm_window *w;

				w = wm_find(wmgr, cw->id);
				if (w) {
					if (cw->scroll_lock)
						wm_set_flags(wmgr, cw->id,
						    w->flags |
						    WM_WIN_SCROLL_LOCK);
					else
						wm_set_flags(wmgr, cw->id,
						    w->flags &
						    ~WM_WIN_SCROLL_LOCK);
				}
			}
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_INPUT_LOCK:
		{
			struct client_window *cw;

			cw = cwin_focused();
			if (!cw || cw->dead)
				break;
			cw->input_lock = !cw->input_lock;
			if (client_mode == CLIENT_MODE_TURBO) {
				struct wm_window *w;

				w = wm_find(wmgr, cw->id);
				if (w) {
					if (cw->input_lock)
						wm_set_flags(wmgr, cw->id,
						    w->flags |
						    WM_WIN_INPUT_LOCK);
					else
						wm_set_flags(wmgr, cw->id,
						    w->flags &
						    ~WM_WIN_INPUT_LOCK);
				}
			}
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_MOUSE_PASSTHRU:
		{
			struct client_window *cw;

			cw = cwin_focused();
			if (!cw || cw->dead)
				break;
			cw->mouse_passthru = !cw->mouse_passthru;
			notice_show(cw->mouse_passthru ?
			    "mouse passthrough on" : "mouse passthrough off");
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	case KEYS_ACTION_SESSION_LIST:
		if (client_mode != CLIENT_MODE_MINIMAL)
			session_picker_show();
		break;
	case KEYS_ACTION_SHARE_MENU:
		if (is_remote)
			notice_show("sharing is managed on the host of a "
			    "remote session");
		else if (client_mode != CLIENT_MODE_MINIMAL)
			share_menu_show();
		break;
	case KEYS_ACTION_PASTE:
		sel_paste();
		break;
	case KEYS_ACTION_CLIPBOARD_SYNC:
		sel_clipboard_sync();
		break;
	case KEYS_ACTION_TOGGLE_MODE:
		mode_toggle();
		break;
	case KEYS_ACTION_COMMAND:
		cmdline_show();
		break;
	case KEYS_ACTION_REDISPLAY:
		/* re-request every window's screen and force a full local
		 * repaint, so a pane left stale (e.g. an alt-screen app that
		 * did not repaint) is resynced on demand.  repair the panes
		 * first: a pane holding no VT stays blank however often the
		 * screen is redrawn. */
		if (client_mode != CLIENT_MODE_TURBO)
			screen_repair_panes();
		mconn_request_refresh_all();
		turbo_need_full = 1;
		tile_need_full = 1;
		taskbar_invalidate();
		need_render = 1;
		need_taskbar = 1;
		break;
	case KEYS_ACTION_ARRANGE_GRID:
		layout_dirty = 1;
		if (client_mode == CLIENT_MODE_TURBO && wmgr) {
			int gi;

			/* windows are about to move; drop a stale selection */
			if (sel_active())
				sel_clear();
			wm_arrange_grid(wmgr);
			for (gi = 0; gi < wm_count(wmgr); gi++) {
				struct wm_window *gw;

				gw = wm_window_at(wmgr, gi);
				if (gw && !gw->minimized)
					turbo_sync_size(gw->id);
			}
			turbo_save_layout(session_name);
			turbo_need_full = 1;
			need_render = 1;
			need_taskbar = 1;
		}
		break;
	default:
		break;
	}
}

/* ---- color picker helpers ---- */

int color_picker_visible;

void
color_picker_set_theme(uint32_t id, const struct tui_theme *t)
{
	wm_set_theme(wmgr, id, t);
	need_render = 1;
}

const struct tui_theme *
color_picker_get_theme(uint32_t id)
{
	return wm_get_theme(wmgr, id);
}

/* ---- mouse handling ---- */

static int
focused_wants_mouse(void)
{
	struct client_window *cw = cwin_focused();

	return cw && cw->vt && (cw->vt->modes & VT_MODE_MOUSE);
}

/* forward a saved press event to the PTY as a click-through */
static void
sel_forward_press(void)
{
	struct mconn *mc = mconn_focused();

	if (sel_press_seq.len > 0 && mc && focused_wants_mouse())
		mconn_ipc_send(mc, IPC_MSG_INPUT,
		    sel_press_seq.data, (uint32_t)sel_press_seq.len);
}

/* Mouse passthrough forwards a mouse event straight to the focused app,
 * bypassing selection, scrollback, and window management, so a drag can
 * reach the app (e.g. a nested lumi). There are two ways in:
 *
 *   - the per-window mouse_passthru toggle (Ctrl-A M), which is sticky and
 *     can be enabled at each layer to reach a lumi nested several deep;
 *   - holding Alt, a transient per-event override, enabled only when the
 *     attach.mouse-passthru-alt config option is set.
 *
 * The Alt override forwards with the Alt button bit stripped, so the app
 * sees a plain event. MOUSE_ALT_SGR_BIT is the raw mouse-protocol button
 * bit (meta/alt) that carries TKBD_MOD_ALT in the report. */
#define MOUSE_ALT_SGR_BIT	8

/* Forward a mouse report to the child with the given raw button bit
 * cleared, so the app sees an unmodified event. Handles X10 (ESC [ M ...)
 * and SGR 1006 (ESC [ < ...) reports; any other encoding is forwarded
 * unchanged. */
static void
mconn_send_mouse_stripped(struct mconn *mc, const struct tkbd_seq *seq,
    int strip_bit)
{
	const char *d = seq->data;
	size_t n = seq->len;
	char buf[TKBD_SEQ_MAX * 2];

	if (n < 3 || d[0] != '\033' || d[1] != '[') {
		mconn_ipc_send(mc, IPC_MSG_INPUT, d, (uint32_t)n);
		return;
	}

	if (d[2] == 'M' && n >= 6) {
		/* X10: ESC [ M Cb Cx Cy, where Cb = button + 32 */
		int cb = (unsigned char)d[3] - 32;

		if (n > sizeof(buf)) {
			mconn_ipc_send(mc, IPC_MSG_INPUT, d, (uint32_t)n);
			return;
		}
		memcpy(buf, d, n);
		buf[3] = (char)((cb & ~strip_bit) + 32);
		mconn_ipc_send(mc, IPC_MSG_INPUT, buf, (uint32_t)n);
		return;
	}

	if (d[2] == '<') {
		/* SGR 1006: ESC [ < Cb ; Cx ; Cy (M|m) */
		const char *semi = memchr(d, ';', n);
		int cb, wn;

		if (!semi) {
			mconn_ipc_send(mc, IPC_MSG_INPUT, d, (uint32_t)n);
			return;
		}
		cb = (int)strtol(d + 3, NULL, 10) & ~strip_bit;
		wn = snprintf(buf, sizeof(buf), "\033[<%d%.*s", cb,
		    (int)(n - (size_t)(semi - d)), semi);
		if (wn <= 0 || (size_t)wn > sizeof(buf)) {
			mconn_ipc_send(mc, IPC_MSG_INPUT, d, (uint32_t)n);
			return;
		}
		mconn_ipc_send(mc, IPC_MSG_INPUT, buf, (uint32_t)wn);
		return;
	}

	/* urxvt 1015 or anything else: forward unchanged */
	mconn_ipc_send(mc, IPC_MSG_INPUT, d, (uint32_t)n);
}

/* When passthrough applies to this event, forward it to the focused app
 * and return 1; otherwise return 0 and let normal handling run. The caller
 * must have ruled out overlays. A sticky mouse_passthru window forwards the
 * event raw; Alt forwards it with the Alt bit stripped. Both require the
 * app to have requested mouse tracking, so a report is never sent to an
 * app that did not ask for one. */
static int
mouse_try_passthrough(const struct tkbd_seq *seq)
{
	struct client_window *cw = cwin_focused();
	struct mconn *mc;

	if (!cw || !focused_wants_mouse())
		return 0;
	if (!cw->mouse_passthru &&
	    !(mouse_alt_passthru && (seq->mod & TKBD_MOD_ALT)))
		return 0;

	mc = mconn_focused();
	if (seq->len > 0 && mc) {
		if (cw->mouse_passthru)
			mconn_ipc_send(mc, IPC_MSG_INPUT,
			    seq->data, (uint32_t)seq->len);
		else
			mconn_send_mouse_stripped(mc, seq, MOUSE_ALT_SGR_BIT);
	}
	return 1;
}

static int
focused_wants_bracketed_paste(void)
{
	struct client_window *cw = cwin_focused();

	return cw && cw->vt && (cw->vt->modes & VT_MODE_BRACKETPASTE);
}

/* paste last copied text into focused PTY, wrapping with bracketed
 * paste only when the child has requested it */
static void
sel_paste(void)
{
	const char *buf;
	size_t len;
	struct mconn *mc;

	buf = sel_copy_buf();
	len = sel_copy_len();
	if (len == 0)
		return;
	mc = mconn_focused();
	if (!mc)
		return;

	/* 13-b: bracket the whole run (both markers plus the content) as one
	 * atomic unit at the IPC level, distinct from the terminal's own
	 * \033[200~/201~ bracketed-paste markers below. In multi-writer mode
	 * another connection's own input could otherwise land on the
	 * mserver's event loop between any two of these messages and get
	 * written to the PTY in the middle of this paste. */
	mconn_ipc_send_empty(mc, IPC_MSG_INPUT_BEGIN);
	if (focused_wants_bracketed_paste())
		mconn_ipc_send(mc, IPC_MSG_INPUT, "\033[200~", 6);
	mconn_ipc_send(mc, IPC_MSG_INPUT, buf, (uint32_t)len);
	if (focused_wants_bracketed_paste())
		mconn_ipc_send(mc, IPC_MSG_INPUT, "\033[201~", 6);
	mconn_ipc_send_empty(mc, IPC_MSG_INPUT_END);

	/* the highlighted selection has served its purpose */
	if (sel_active())
		sel_clear();
}

/* feed child output into a window's terminal state.  if the window owns
 * the active selection and this output scrolls its content, clear the
 * now-stale selection so the highlight does not linger over new text. */
static void
cwin_feed_output(struct client_window *cw, uint32_t win_id,
    const char *buf, uint32_t len)
{
	unsigned gen0 = 0;
	int watch;

	watch = sel_active() && sel_owner() == cw->id && cw->vt->buf;
	if (watch)
		gen0 = vt_buf_scroll_gen(cw->vt->buf);

	predict_confirm(cw->pred, cw->vt, buf, len);
	vt_parse_feed(cw->parser, buf, len);
	sync_vt_title(win_id, cw->vt);

	if (watch && vt_buf_scroll_gen(cw->vt->buf) != gen0)
		sel_clear();
}

/* left-click on the taskbar, when it is showing the window-list,
 * switches focus to the clicked tab, the same way the window-select
 * hotkey does. returns 1 if the click was on the taskbar and has been
 * fully handled (hit or miss), 0 if the caller should process it as a
 * normal content-area click. */
static int
handle_tabbar_click(int row, int col, const struct tkbd_seq *seq)
{
	uint32_t pid;
	int wcol;

	if (!taskbar_visible || seq->key != TKBD_MOUSE_LEFT ||
	    (seq->mod & TKBD_MOD_MOTION))
		return 0;
	if (row != (taskbar_get_position(taskbar) ? 0 : content_rows))
		return 0;

	/* the window-list variable is assumed to lead the taskbar format
	 * (the default), preceded only by the fixed watch-degraded
	 * warning; a customized taskbar.format with other text before
	 * ${window-list} will make clicks land on the wrong tab. */
	wcol = col - (sessdir_watch_degraded ?
	    (int)strlen("[!watch] ") : 0);
	if (wcol >= 0 && win_list_hit_test(wcol, &pid))
		micro_select_window(pid);
	return 1;
}

static void
handle_mouse_turbo(struct iox_loop *loop, const struct tkbd_seq *seq)
{
	int row, col;
	uint32_t id;
	enum wm_hit area;

	/* tkbd converts SGR 1-based coords to 0-based */
	row = seq->y;
	col = seq->x;

	if (handle_tabbar_click(row, col, seq))
		return;

	/* motion events (button held + move) */
	if (seq->mod & TKBD_MOD_MOTION) {
		/* text selection: deferred press -> begin drag */
		if (sel_pending) {
			struct wm_window *sw;

			sw = wm_find(wmgr, sel_press_id);
			if (sw) {
				if (row < sw->y)
					row = sw->y;
				else if (row >= sw->y + sw->h)
					row = sw->y + sw->h - 1;
				if (col < sw->x)
					col = sw->x;
				else if (col >= sw->x + sw->w)
					col = sw->x + sw->w - 1;
				sel_begin(sel_press_id, sel_press_row,
				    sel_press_col, sw->x, sw->w);
			} else {
				sel_begin(sel_press_id, sel_press_row,
				    sel_press_col, 0, wm_cols(wmgr));
			}
			sel_update(row, col);
			sel_pending = 0;
			need_render = 1;
			return;
		}
		if (sel_active()) {
			struct wm_window *sw;

			sw = wm_find(wmgr, sel_press_id);
			if (sw) {
				if (row < sw->y)
					row = sw->y;
				else if (row >= sw->y + sw->h)
					row = sw->y + sw->h - 1;
				if (col < sw->x)
					col = sw->x;
				else if (col >= sw->x + sw->w)
					col = sw->x + sw->w - 1;
			}
			switch (sel_get_mode()) {
			case SEL_MODE_WORD:
				sel_update_word(row, col,
				    wm_screen(wmgr), wm_cols(wmgr));
				break;
			case SEL_MODE_LINE:
				sel_update_line(row);
				break;
			default:
				sel_update(row, col);
				break;
			}
			need_render = 1;
			return;
		}

		if (wm_mouse_drag(wmgr, row, col)) {
			/* if resizing, update VT + PTY in real-time */
			if (wm_drag_state(wmgr) == WM_DRAG_RESIZING) {
				struct wm_window *win;
				uint32_t did = wm_drag_id(wmgr);

				win = wm_find(wmgr, did);
				if (win) {
					struct client_window *cw;

					cw = cwin_find(did);
					if (cw)
						vt_state_resize(cw->vt,
						    win->h, win->w);
					{
						struct mconn *dmc;

						dmc = mconn_find_by_pid(
						    (pid_t)did);
						if (dmc)
							mconn_ipc_send_size(
							    dmc,
							    IPC_MSG_WIN_RESIZE,
							    win->h, win->w);
					}
				}
			}
			if (wm_drag_state(wmgr) == WM_DRAG_SCROLLING &&
			    scrollback_mode) {
				struct wm_window *win;
				uint32_t did = wm_drag_id(wmgr);

				win = wm_find(wmgr, did);
				if (win) {
					struct client_window *cw;

					cw = cwin_find(did);
					if (cw && cw->vt) {
						struct vt_buf *p;
						int vis, total, max_off;

						p = cw->vt->targets[
						    VT_TARGET_PRIMARY];
						vis = vt_buf_rows(p);
						total =
						    vt_buf_scrollback_lines(
						    p) + vis;
						max_off = total - vis;
						if (max_off > 0)
							scrollback_offset =
							    (int)((1.0f -
							    win->scroll_pos) *
							    (float)max_off +
							    0.5f);
						else
							scrollback_offset = 0;
						if (scrollback_offset < 0)
							scrollback_offset = 0;
					}
				}
				need_taskbar = 1;
			}
			need_render = 1;
		}
		return;
	}

	/* mouse wheel: scroll history, or forward to child in alt screen */
	if (seq->key == TKBD_MOUSE_WHEEL_UP ||
	    seq->key == TKBD_MOUSE_WHEEL_DOWN) {
		struct client_window *fcw = cwin_focused();

		if (sel_active()) {
			sel_clear();
			turbo_need_full = 1;
		}
		if (fcw && fcw->vt &&
		    fcw->vt->active_target != VT_TARGET_ALT) {
			if (seq->key == TKBD_MOUSE_WHEEL_UP) {
				if (!scrollback_mode)
					scrollback_enter();
				scrollback_offset += 3;
			} else {
				if (scrollback_mode) {
					scrollback_offset -= 3;
					if (scrollback_offset <= 0)
						scrollback_leave();
				}
			}
			need_render = 1;
			need_taskbar = 1;
		} else if (fcw && fcw->vt && focused_wants_mouse()) {
			struct mconn *mc = mconn_focused();

			if (seq->len > 0 && mc)
				mconn_ipc_send(mc, IPC_MSG_INPUT,
				    seq->data, (uint32_t)seq->len);
		}
		return;
	}

	if (seq->key == TKBD_MOUSE_LEFT) {
		enum wm_drag drag;

		/* clear previous selection on new click */
		if (sel_active()) {
			sel_clear();
			need_render = 1;
		}

		drag = wm_mouse_press(wmgr, row, col, &id, &area);
		/* wm_mouse_press focuses the clicked window --
		 * sync globals so watched_id/vt track wmgr */
		if (area != WM_HIT_NONE) {
			turbo_sync_focus();
			mconn_sync_winlist();
			need_render = 1;
			need_taskbar = 1;
		}
		if (area == WM_HIT_CLOSE) {
			struct mconn *cmc;

			cmc = mconn_find_by_pid((pid_t)id);
			if (cmc) {
				mconn_ipc_send_empty(cmc,
				    IPC_MSG_KILL);
			} else {
				/* dead window: remove directly */
				struct client_window *cw;

				cw = cwin_find(id);
				if (cw && cw->dead)
					remove_window(loop, id);
			}
			return;
		}
		if (area == WM_HIT_MINIMIZE) {
			wm_minimize(wmgr, id);
			micro_cycle_focus(1);
			need_render = 1;
			need_taskbar = 1;
			return;
		}
		if (area == WM_HIT_MAXIMIZE) {
			wm_toggle_maximize(wmgr, id);
			turbo_sync_size(id);
			need_render = 1;
			return;
		}
		if (area == WM_HIT_SCROLLBAR && scrollback_mode) {
			struct wm_window *win = wm_find(wmgr, id);

			if (win) {
				int fy = win->y - 1;
				int arrow_top = fy + 1;
				int arrow_bot = fy + win->h;

				if (win->h >= 4 &&
				    row == arrow_top) {
					/* up arrow: scroll back one line */
					scrollback_offset++;
				} else if (win->h >= 4 &&
				    row == arrow_bot) {
					/* down arrow: scroll forward */
					if (scrollback_offset > 0)
						scrollback_offset--;
				} else if (drag == WM_DRAG_SCROLLING) {
					/* thumb: drag started by wm */
				} else {
					/* track: page up or down based on
					 * click position vs thumb */
					float click_pos;

					click_pos =
					    wm_scroll_pos_from_row(wmgr,
					    id, row);
					if (click_pos < win->scroll_pos)
						scrollback_offset +=
						    content_rows / 2;
					else
						scrollback_offset -=
						    content_rows / 2;
					if (scrollback_offset < 0)
						scrollback_offset = 0;
				}
				need_render = 1;
				need_taskbar = 1;
			}
			return;
		}
		if (area == WM_HIT_CONTENT) {
			int near;

			near = (id == sel_click_id &&
			    abs(row - sel_click_row) <= 0 &&
			    abs(col - sel_click_col) <= 2);

			if (near && sel_dblclick_timer_id >= 0) {
				sel_click_count++;
				iox_timer_remove(loop, sel_dblclick_timer_id);
			} else {
				sel_click_count = 1;
			}
			sel_dblclick_timer_id = iox_timer_add(loop, 500,
			    on_dblclick_timeout, NULL);
			sel_click_row = row;
			sel_click_col = col;
			sel_click_id = id;

			if (sel_click_count == 2) {
				struct wm_window *sw;

				sw = wm_find(wmgr, id);
				if (sw) {
					const struct vt_cell *scr;

					scr = wm_screen(wmgr);
					sel_begin_word(id, row, col,
					    sw->x, sw->w,
					    scr, wm_cols(wmgr));
				}
				sel_press_id = id;
				turbo_need_full = 1;
				need_render = 1;
				return;
			}
			if (sel_click_count >= 3) {
				struct wm_window *sw;

				sel_click_count = 3;
				sw = wm_find(wmgr, id);
				if (sw)
					sel_begin_line(id, row,
					    sw->x, sw->w);
				sel_press_id = id;
				turbo_need_full = 1;
				need_render = 1;
				return;
			}
			/* single click: defer for drag detection */
			sel_pending = 1;
			sel_press_row = row;
			sel_press_col = col;
			sel_press_id = id;
			sel_press_seq = *seq;
			return;
		}
		if (drag != WM_DRAG_IDLE)
			need_render = 1;
		return;
	}

	if (seq->key == TKBD_MOUSE_RIGHT) {
		sel_paste();
		return;
	}

	if (seq->key == TKBD_MOUSE_RELEASE) {
		/* deferred press with no motion -> click-through */
		if (sel_pending) {
			sel_pending = 0;
			if (focused_wants_mouse()) {
				sel_forward_press();
				{
					struct mconn *mc = mconn_focused();

					if (seq->len > 0 && mc)
						mconn_ipc_send(mc,
						    IPC_MSG_INPUT,
						    seq->data,
						    (uint32_t)seq->len);
				}
			}
			return;
		}

		/* finish active selection */
		if (sel_active()) {
			const struct vt_cell *scr = wm_screen(wmgr);
			int nr = wm_rows(wmgr);
			int nc = wm_cols(wmgr);

			sel_finish(scr, nr, nc);
			need_render = 1;
			return;
		}

		/* scrollbar drag release: convert scroll_pos to offset */
		if (scrollback_mode &&
		    wm_drag_state(wmgr) == WM_DRAG_SCROLLING) {
			struct wm_window *win;
			int resized = 0;

			id = wm_mouse_release(wmgr, &resized);
			win = wm_find(wmgr, id);
			if (win) {
				struct client_window *cw;
				struct vt_buf *primary;
				int vis, total, max_off;

				cw = cwin_find(id);
				if (cw && cw->vt) {
					primary = cw->vt->targets[
					    VT_TARGET_PRIMARY];
					vis = vt_buf_rows(primary);
					total = vt_buf_scrollback_lines(
					    primary) + vis;
					max_off = total - vis;
					if (max_off > 0)
						scrollback_offset =
						    (int)((1.0f -
						    win->scroll_pos) *
						    (float)max_off + 0.5f);
					else
						scrollback_offset = 0;
					if (scrollback_offset < 0)
						scrollback_offset = 0;
				}
			}
			need_render = 1;
			need_taskbar = 1;
			return;
		}

		{
			int resized = 0;

			id = wm_mouse_release(wmgr, &resized);
			if (resized) {
				struct wm_window *win = wm_find(wmgr, id);

				if (win) {
					struct client_window *cw;

					cw = cwin_find(id);
					if (cw)
						vt_state_resize(cw->vt,
						    win->h, win->w);
					{
						struct mconn *rmc;

						rmc = mconn_find_by_pid(
						    (pid_t)id);
						if (rmc)
							mconn_ipc_send_size(
							    rmc,
							    IPC_MSG_WIN_RESIZE,
							    win->h, win->w);
					}
				}
				need_render = 1;
			}
		}
		return;
	}
}

static void
handle_mouse(struct iox_loop *loop, const struct tkbd_seq *seq)
{
	int row, col;

	/* Forward the event straight to a focused app that wants the mouse,
	 * bypassing selection, scrollback, and window management, so a drag
	 * can reach the app (e.g. a nested lumi). Applies when the window's
	 * mouse_passthru toggle is on or Alt is held. */
	if (!overlay_visible && mouse_try_passthrough(seq))
		return;

	if (client_mode == CLIENT_MODE_TURBO && !overlay_visible) {
		handle_mouse_turbo(loop, seq);
		return;
	}

	/* overlays don't handle mouse yet */
	if (overlay_visible)
		return;

	row = seq->y;
	col = seq->x;

	if (handle_tabbar_click(row, col, seq))
		return;

	/* text selection in tiled/screen mode. clamp the drag point to the
	 * content area so a stray edge coordinate cannot extend the
	 * selection past the visible screen (mirrors the turbo path). */
	if (seq->mod & TKBD_MOD_MOTION) {
		if (row < 0)
			row = 0;
		else if (row >= content_rows)
			row = content_rows - 1;
		if (col < 0)
			col = 0;
		else if (col >= content_cols)
			col = content_cols - 1;
		if (sel_pending) {
			sel_begin(0, sel_press_row, sel_press_col,
			    0, content_cols);
			sel_update(row, col);
			sel_pending = 0;
			tile_need_full = 1;
			need_render = 1;
			return;
		}
		if (sel_active()) {
			switch (sel_get_mode()) {
			case SEL_MODE_WORD:
				sel_update_word(row, col,
				    tile_screen(tilemgr),
				    tile_cols(tilemgr));
				break;
			case SEL_MODE_LINE:
				sel_update_line(row);
				break;
			default:
				sel_update(row, col);
				break;
			}
			tile_need_full = 1;
			need_render = 1;
			return;
		}
		return;
	}

	/* mouse wheel: scroll history, or forward to child in alt screen */
	if (seq->key == TKBD_MOUSE_WHEEL_UP ||
	    seq->key == TKBD_MOUSE_WHEEL_DOWN) {
		struct client_window *fcw = cwin_focused();

		if (sel_active()) {
			sel_clear();
			tile_need_full = 1;
		}
		if (fcw && fcw->vt &&
		    fcw->vt->active_target != VT_TARGET_ALT) {
			if (seq->key == TKBD_MOUSE_WHEEL_UP) {
				if (!scrollback_mode)
					scrollback_enter();
				scrollback_offset += 3;
			} else {
				if (scrollback_mode) {
					scrollback_offset -= 3;
					if (scrollback_offset <= 0)
						scrollback_leave();
				}
			}
			need_render = 1;
			need_taskbar = 1;
		} else if (fcw && fcw->vt && focused_wants_mouse()) {
			struct mconn *mc = mconn_focused();

			if (seq->len > 0 && mc)
				mconn_ipc_send(mc, IPC_MSG_INPUT,
				    seq->data, (uint32_t)seq->len);
		}
		return;
	}

	if (seq->key == TKBD_MOUSE_LEFT) {
		int near;

		if (sel_active()) {
			sel_clear();
			tile_need_full = 1;
			need_render = 1;
		}

		near = (sel_click_id == 0 &&
		    abs(row - sel_click_row) <= 0 &&
		    abs(col - sel_click_col) <= 2);

		if (near && sel_dblclick_timer_id >= 0) {
			sel_click_count++;
			iox_timer_remove(loop, sel_dblclick_timer_id);
		} else {
			sel_click_count = 1;
		}
		sel_dblclick_timer_id = iox_timer_add(loop, 500,
		    on_dblclick_timeout, NULL);
		sel_click_row = row;
		sel_click_col = col;
		sel_click_id = 0;

		if (sel_click_count == 2) {
			const struct vt_cell *scr;
			int nc;

			scr = tile_screen(tilemgr);
			nc = tile_cols(tilemgr);
			sel_begin_word(0, row, col, 0, nc, scr, nc);
			sel_press_id = 0;
			tile_need_full = 1;
			need_render = 1;
			return;
		}
		if (sel_click_count >= 3) {
			sel_click_count = 3;
			sel_begin_line(0, row, 0, content_cols);
			sel_press_id = 0;
			tile_need_full = 1;
			need_render = 1;
			return;
		}
		/* defer press for drag detection */
		sel_pending = 1;
		sel_press_row = row;
		sel_press_col = col;
		sel_press_id = 0;
		sel_press_seq = *seq;
		return;
	}

	if (seq->key == TKBD_MOUSE_RIGHT) {
		sel_paste();
		return;
	}

	if (seq->key == TKBD_MOUSE_RELEASE) {
		if (sel_pending) {
			sel_pending = 0;
			if (focused_wants_mouse()) {
				sel_forward_press();
				{
					struct mconn *mc = mconn_focused();

					if (seq->len > 0 && mc)
						mconn_ipc_send(mc,
						    IPC_MSG_INPUT,
						    seq->data,
						    (uint32_t)seq->len);
				}
			}
			return;
		}
		if (sel_active()) {
			const struct vt_cell *scr;
			int nr, nc;

			scr = tile_screen(tilemgr);
			nr = tile_rows(tilemgr);
			nc = tile_cols(tilemgr);
			sel_finish(scr, nr, nc);
			tile_need_full = 1;
			need_render = 1;
			return;
		}
		return;
	}
}

/* ---- input handling ---- */

static char stdin_buf[4096];
static int stdin_buflen;
static size_t stdin_osc_hold;	/* tail bytes kept from the key parser: an
					 * unfinished OSC reply, see stdin_osc_extract() */

/* A kitty graphics reply from the outer terminal, as the APC payload
 * between ESC _ and ST ("Gi=31,I=7;OK"): hand it to the window whose
 * command it answers, and keep the id the host assigned to an image
 * number so the window's store knows what the host calls that image. */
static void
stdin_kgfx_reply(const char *data, size_t len)
{
	struct kgfx_ctl c;
	struct client_window *cw;
	struct mconn *mc;
	uint32_t win;
	char out[320];
	int n;

	kgfx_ctl_parse(data, len, &c);
	if (c.img && len >= c.ctl_len + 4 &&
	    strncmp(data + c.ctl_len + 2, "OK", 2) != 0 &&
	    (win = kgfx_lazy_take(c.img)) != 0) {
		/* the host dropped an image a lazy replay only re-placed:
		 * have the image's commands sent again in full */
		if ((cw = cwin_find(win)) != NULL) {
			uint32_t grp = win_gfx_group_find(cw, c.img, 0);
			int i;

			for (i = 0; i < cw->gfx_n; i++)
				if (cw->gfx[i].grp == grp)
					cw->gfx[i].lost = 1;
			gfx_emit_new = 1;
			need_render = 1;
		}
		return;
	}
	win = kgfx_pend_take(c.num, c.img);
	if (!win)
		return;				/* nobody asked: a stray reply */

	if (c.num && c.img && (cw = cwin_find(win)) != NULL) {
		int i;

		for (i = 0; i < cw->gfx_n; i++)
			if (cw->gfx[i].num == c.num && cw->gfx[i].id == 0)
				cw->gfx[i].id = c.img;
	}

	mc = mconn_find_by_pid((pid_t)win);
	if (!mc)
		return;
	n = snprintf(out, sizeof(out), "\033_%.*s\033\\", (int)len, data);
	if (n > 0 && n < (int)sizeof(out))
		mconn_ipc_send(mc, IPC_MSG_INPUT, out, (uint32_t)n);
}

/* Longest unfinished terminal reply that is held back from the key parser
 * while waiting for its terminator.  A color reply is around 25 bytes and a
 * graphics reply under 40; past this the bytes are not a reply and go to
 * the key parser after all. */
#define STDIN_OSC_HOLD_MAX 128

/* Does buf begin a terminal reply: an OSC, ESC ] <digits> ; ..., or a kitty
 * graphics APC, ESC _ G ..., either ended by ESC \ (an OSC also by BEL),
 * or a window size report, ESC [ 4|6 ; <digits> ; <digits> t?
 * Returns the bytes it occupies, 0 if buf does not begin one (an Alt+]
 * keystroke, say), or -1 if it begins one that has not finished yet.  On
 * success *plen is the payload length, the bytes after the two-byte
 * introducer, and *kind is that introducer's second byte. */
static int
osc_reply_scan(const char *buf, size_t len, size_t *plen, int *kind)
{
	size_t i;

	if (len < 2 || buf[0] != '\033')
		return 0;
	*kind = buf[1];
	if (buf[1] == '_') {
		if (len == 2)
			return -1;
		if (buf[2] != 'G')
			return 0;
		i = 3;
	} else if (buf[1] == ']') {
		for (i = 2; i < len && buf[i] >= '0' && buf[i] <= '9'; i++)
			;
		if (i == len)
			return -1;
		if (i == 2 || buf[i] != ';')
			return 0;
	} else if (buf[1] == '[') {
		/* a size report, ESC [ 4|6 ; height ; width t */
		int fields = 0;

		for (i = 2; i < len; i++) {
			if (buf[i] == ';')
				fields++;
			else if (buf[i] == 't')
				break;
			else if (buf[i] < '0' || buf[i] > '9')
				return 0;
			if (i == 2 && buf[i] != '4' && buf[i] != '6')
				return 0;
			if (i == 3 && buf[i] != ';')
				return 0;
		}
		if (i == len)
			return -1;
		if (fields != 2)
			return 0;
		*plen = i - 2;
		return (int)i + 1;
	} else {
		return 0;
	}
	for (; i < len; i++) {
		if (buf[i] == '\a' && *kind == ']') {
			*plen = i - 2;
			return (int)i + 1;
		}
		if (buf[i] == '\033') {
			if (i + 1 == len)
				return -1;
			if (buf[i + 1] == '\\') {
				*plen = i - 2;
				return (int)i + 2;
			}
			return 0;
		}
	}
	return -1;
}

/* Pull the terminal's replies out of stdin_buf before the key parser sees
 * them.  tkbd_parse() knows neither OSC nor APC: it would read a color
 * reply as Alt+] followed by typed characters, or a graphics reply as
 * Alt+_ and more, and forward it to the focused window as keystrokes,
 * where it lands on a shell's command line as "^[]11;rgb:...".
 *
 * Complete replies are handled and cut out here: a color reply is learned
 * (term_color_learn), a size report too (term_cell_learn), and a graphics
 * reply is routed to the window that asked (stdin_kgfx_reply).  An unfinished one at the tail of the buffer
 * is withheld from the key parser, but only while that kind of reply is
 * actually expected, so an ordinary Alt+] or Alt+_ keystroke is never
 * delayed.  Returns the number of tail bytes to withhold. */
static size_t
stdin_osc_extract(void)
{
	int i = 0;

	while (i < stdin_buflen) {
		size_t plen = 0;
		int n, kind = 0;

		if (stdin_buf[i] != '\033') {
			i++;
			continue;
		}
		n = osc_reply_scan(stdin_buf + i, (size_t)(stdin_buflen - i),
		    &plen, &kind);
		if (n > 0) {
			if (kind == '_')
				stdin_kgfx_reply(stdin_buf + i + 2, plen);
			else if (kind == '[')
				term_cell_learn(stdin_buf + i + 2, plen);
			else
				term_color_learn(stdin_buf + i + 2, plen);
			memmove(stdin_buf + i, stdin_buf + i + n,
			    (size_t)(stdin_buflen - i - n));
			stdin_buflen -= n;
			continue;
		}
		if (n < 0 && stdin_buflen - i <= STDIN_OSC_HOLD_MAX &&
		    (kind == '_' ? kgfx_pend_n > 0 || kgfx_lazy_expected() :
		    term_reply_expected()))
			return (size_t)(stdin_buflen - i);
		i++;
	}
	return 0;
}

/* An outer-terminal bracketed paste in progress.  The target window and the
 * decision to bracket are pinned when the paste begins and held for its whole
 * length, so a focus change between the begin, the body and the end marker
 * cannot split the paste across windows or leave a child's reader stuck
 * mid-paste.  paste_pid is the pinned window (0 when idle); paste_bracketed
 * records whether we opened with \033[200~ and so owe a closing \033[201~. */
static int in_paste;
static pid_t paste_pid;
static int paste_bracketed;

/* A lone trailing ESC in the input buffer is ambiguous: it is either the
 * ESC key, or the split start of an escape/mouse sequence whose remainder
 * has not been read yet. Terminals that deliver mouse reports in chunks
 * that fall on the ESC boundary (macOS Terminal.app) would otherwise have
 * the report shredded into stray keystrokes. Hold the ESC this long for a
 * continuation; if none arrives, treat it as the ESC key. */
#define ESC_HOLD_MS 25
static int esc_hold_timer_id = -1;

/* end any in-progress bracketed paste without requiring a PASTE_END
 * marker from the outer terminal.  see sel_clear_on_focus_change().  If we
 * had opened a bracket, close it on the same window first so the child's
 * reader is not left accumulating a paste that never ends. */
static void
paste_cancel(void)
{
	if (in_paste && paste_bracketed && paste_pid) {
		struct mconn *mc = mconn_find_by_pid(paste_pid);

		if (mc)
			mconn_ipc_send(mc, IPC_MSG_INPUT, "\033[201~", 6);
	}
	in_paste = 0;
	paste_pid = 0;
	paste_bracketed = 0;
}

static void
dispatch_input(struct iox_loop *loop, const struct tkbd_seq *seq)
{
	enum keys_action action;

	if (seq->type == TKBD_MOUSE) {
		handle_mouse(loop, seq);
		return;
	}

	/* command input line captures all keyboard input while open */
	if (cmdline_visible) {
		cmdline_input(seq);
		return;
	}

	/* bracketed paste: intercept boundaries from the outer terminal.
	 * while inside a paste, bypass the prefix key machine and forward
	 * content directly to the child PTY. */
	if (seq->key == TKBD_KEY_PASTE_BEGIN) {
		struct mconn *mc = mconn_focused();

		/* pin the target and the bracket decision for the whole paste */
		in_paste = 1;
		paste_pid = mc ? mc->pid : 0;
		paste_bracketed = focused_wants_bracketed_paste();
		if (mc && paste_bracketed)
			mconn_ipc_send(mc, IPC_MSG_INPUT, "\033[200~", 6);
		return;
	}
	if (seq->key == TKBD_KEY_PASTE_END) {
		/* close only a bracket we opened, on the window we opened it
		 * on, so the markers stay balanced even if focus moved */
		if (in_paste && paste_bracketed && paste_pid) {
			struct mconn *mc = mconn_find_by_pid(paste_pid);

			if (mc)
				mconn_ipc_send(mc, IPC_MSG_INPUT,
				    "\033[201~", 6);
		}
		in_paste = 0;
		paste_pid = 0;
		paste_bracketed = 0;
		return;
	}
	if (in_paste) {
		/* body goes to the pinned window, never the currently focused
		 * one, so a focus change mid-paste cannot divert it */
		if (seq->len > 0 && paste_pid) {
			struct mconn *mc = mconn_find_by_pid(paste_pid);

			if (mc)
				mconn_ipc_send(mc, IPC_MSG_INPUT,
				    seq->data, (uint32_t)seq->len);
		}
		return;
	}

	/* route through active UI layers */
	if (active_app) {
		int rc = active_app->input(&app_context, seq);

		if (rc == 0)
			app_dismiss(1);
		else if (rc < 0)
			app_dismiss(0);
		return;
	}

	if (color_picker_visible) {
		color_picker_input(seq);
		return;
	}

	if (apps_menu_visible) {
		apps_menu_input(seq);
		return;
	}

	if (share_menu_visible) {
		share_menu_input(seq);
		return;
	}

	if (session_picker_visible) {
		session_picker_input(loop, seq);
		return;
	}

	if (picker_visible) {
		picker_input(seq);
		return;
	}

	if (menu_visible) {
		menu_input(loop, seq);
		return;
	}

	/* resize mode: hjkl/HJKL to adjust pane edges */
	if (resize_mode && tilemgr) {
		uint32_t fid = tile_focused_id(tilemgr);
		int handled = 1;

		switch (seq->ch) {
		case 'h': /* grow left (move left edge left) */
			tile_resize_pane(tilemgr, fid, 0, -1, 1);
			break;
		case 'j': /* grow down (move bottom edge down) */
			tile_resize_pane(tilemgr, fid, 1, 0, 1);
			break;
		case 'k': /* grow up (move top edge up) */
			tile_resize_pane(tilemgr, fid, -1, 0, 1);
			break;
		case 'l': /* grow right (move right edge right) */
			tile_resize_pane(tilemgr, fid, 0, 1, 1);
			break;
		case 'H': /* shrink from left (move left edge right) */
			tile_resize_pane(tilemgr, fid, 0, -1, -1);
			break;
		case 'J': /* shrink from bottom (move bottom edge up) */
			tile_resize_pane(tilemgr, fid, 1, 0, -1);
			break;
		case 'K': /* shrink from top (move top edge down) */
			tile_resize_pane(tilemgr, fid, -1, 0, -1);
			break;
		case 'L': /* shrink from right (move right edge left) */
			tile_resize_pane(tilemgr, fid, 0, 1, -1);
			break;
		default:
			handled = 0;
			break;
		}

		if (seq->key == TKBD_KEY_ENTER ||
		    seq->key == TKBD_KEY_ESC) {
			resize_mode = 0;
			return;
		}

		if (handled) {
			tile_each_pane(tilemgr,
			    tiled_resize_pane_cb, NULL);
			tile_need_full = 1;
			need_render = 1;
			need_taskbar = 1;
			return;
		}

		/* unknown key in resize mode -- exit resize mode */
		resize_mode = 0;
		return;
	}

	/* prefix key state machine (byte-based).
	 * kitty/SS3 sequences deliver key+modifier without a C0 byte;
	 * synthesize the control byte that keys_feed expects. */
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

		if (action == KEYS_ACTION_CONSUMED) {
			/* prefix key received -- the main loop uses a
			 * short poll timeout while keys_get_state() is
			 * PREFIX, so the menu only appears after a real
			 * pause (not on rapid typing). */
			return;
		}
		if (action != KEYS_ACTION_NONE) {
			if (scrollback_mode)
				scrollback_leave();
			dispatch_action(loop, action);
			return;
		}
	}

	/* Escape dismisses a visible selection even outside scrollback */
	if (seq->key == TKBD_KEY_ESC && sel_active() && !scrollback_mode) {
		sel_clear();
		turbo_need_full = 1;
		tile_need_full = 1;
		need_render = 1;
		return;
	}

	/*
	 * scrollback / copy mode.  a copy cursor moves with hjkl + arrows;
	 * v/V/Ctrl-V pick char/line/block granularity; Space sets the mark
	 * then copies; y/Enter yank and exit; Esc aborts a selection or
	 * exits; q exits.
	 */
	if (scrollback_mode) {
		int handled = 1;
		int wx, wy, ww, wh, half;

		if (copy_win_rect(&wx, &wy, &ww, &wh) != 0) {
			wx = 0;
			wy = 0;
			ww = content_cols;
			wh = content_rows;
		}
		half = wh / 2 > 0 ? wh / 2 : 1;

		/* Ctrl-modified vim keys: page moves and block mode */
		if (seq->mod & TKBD_MOD_CTRL) {
			int i;

			switch (seq->key) {
			case TKBD_KEY_U:
				for (i = 0; i < half; i++)
					copy_move_vert(-1);
				goto sb_done;
			case TKBD_KEY_D:
				for (i = 0; i < half; i++)
					copy_move_vert(1);
				goto sb_done;
			case TKBD_KEY_V:
				copy_start(SEL_MODE_BLOCK);
				goto sb_done;
			default:
				break;
			}
		}

		switch (seq->key) {
		case TKBD_KEY_UP:
			copy_move_vert(-1);
			break;
		case TKBD_KEY_DOWN:
			copy_move_vert(1);
			break;
		case TKBD_KEY_LEFT:
			copy_move_horiz(-1);
			break;
		case TKBD_KEY_RIGHT:
			copy_move_horiz(1);
			break;
		case TKBD_KEY_PGUP:
			{
				int i;

				for (i = 0; i < half; i++)
					copy_move_vert(-1);
			}
			break;
		case TKBD_KEY_PGDN:
			{
				int i;

				for (i = 0; i < half; i++)
					copy_move_vert(1);
			}
			break;
		case TKBD_KEY_ESC:
			if (copy_selecting) {
				sel_clear();
				copy_selecting = 0;
				turbo_need_full = 1;
				tile_need_full = 1;
				break;
			}
			scrollback_leave();
			return;
		case TKBD_KEY_ENTER:
			copy_yank();
			return;
		default:
			switch (seq->ch) {
			case 'q':
				scrollback_leave();
				return;
			case 'y':
				copy_yank();
				return;
			case ' ':
				if (copy_selecting) {
					copy_yank();
					return;
				}
				copy_start(SEL_MODE_CHAR);
				break;
			case 'v':
				copy_start(SEL_MODE_CHAR);
				break;
			case 'V':
				copy_start(SEL_MODE_LINE);
				break;
			case 'h':
				copy_move_horiz(-1);
				break;
			case 'l':
				copy_move_horiz(1);
				break;
			case 'k':
				copy_move_vert(-1);
				break;
			case 'j':
				copy_move_vert(1);
				break;
			case '0':
				copy_cur_col = wx;
				copy_extend();
				break;
			case '$':
				copy_cur_col = wx + ww - 1;
				copy_extend();
				break;
			case 'g':
				/* jump to top of history */
				if (!copy_selecting) {
					scrollback_offset = INT_MAX;
					copy_scroll(0);	/* clamp to oldest */
				}
				copy_cur_row = wy;
				copy_extend();
				break;
			case 'G':
				if (!copy_selecting)
					scrollback_offset = 0;
				copy_cur_row = wy + wh - 1;
				copy_extend();
				break;
			default:
				handled = 0;
				break;
			}
			break;
		}

sb_done:
		if (handled) {
			need_render = 1;
			need_taskbar = 1;
		}
		return;
	}

	/* unhandled input -> forward raw sequence to PTY */
	if (seq->len > 0) {
		struct mconn *mc = mconn_focused();
		struct client_window *fcw = cwin_focused();

		/* input lock: discard keystrokes for this window */
		if (fcw && fcw->input_lock)
			return;

		if (mc)
			mconn_ipc_send(mc, IPC_MSG_INPUT,
			    seq->data, (uint32_t)seq->len);

		/* speculative local echo for printable characters.
		 * skip for dead windows (no PTY to echo back), and skip
		 * in a multi-writer session with more than one writer
		 * attached: another writer's input keeps interleaving with
		 * this client's own, so a prediction would usually be wrong
		 * and rolled back rather than usually right. */
		if (mc && share_writer_count <= 1 &&
		    seq->ch >= 0x20 && seq->ch != 0x7F) {
			struct client_window *cw = cwin_focused();

			if (cw && cw->pred) {
				int w = rune_width(seq->ch);

				if (w > 0 &&
				    predict_key(cw->pred, cw->vt,
				    seq->ch, w))
					need_render = 1;
			}
		}
	}
}

static void on_esc_hold_timer(struct iox_loop *lp, void *arg);

/* adapter so tkbd_drain() can reach dispatch_input(), which needs the loop */
static void
stdin_dispatch_cb(void *ctx, const struct tkbd_seq *seq)
{
	dispatch_input((struct iox_loop *)ctx, seq);
}

/* Parse and dispatch as many complete sequences as the buffer holds, then
 * keep any trailing partial for the next read. force_esc, set only by the
 * hold timer, dispatches a held lone ESC as the ESC key. */
static void
stdin_drain(struct iox_loop *loop, int force_esc)
{
	size_t consumed;

	consumed = tkbd_drain(stdin_buf,
	    (size_t)stdin_buflen - stdin_osc_hold, force_esc,
	    stdin_dispatch_cb, loop);

	/* save leftover bytes for next read */
	if (consumed > 0 && consumed < (size_t)stdin_buflen)
		memmove(stdin_buf, stdin_buf + consumed,
		    (size_t)stdin_buflen - consumed);
	stdin_buflen -= (int)consumed;

	/* arm the hold timer while a lone ESC is buffered so a genuine ESC
	 * key still fires promptly when no continuation arrives; cancel it
	 * once the buffer holds anything else. */
	if (stdin_buflen == 1 && stdin_buf[0] == '\033') {
		if (esc_hold_timer_id < 0)
			esc_hold_timer_id = iox_timer_add(loop, ESC_HOLD_MS,
			    on_esc_hold_timer, NULL);
	} else if (esc_hold_timer_id >= 0) {
		iox_timer_remove(loop, esc_hold_timer_id);
		esc_hold_timer_id = -1;
	}
}

/* the held lone ESC got no continuation in time: it was the ESC key. */
static void
on_esc_hold_timer(struct iox_loop *lp, void *arg)
{
	(void)arg;
	esc_hold_timer_id = -1;
	if (stdin_buflen > 0)
		stdin_drain(lp, 1);
}

static void
on_stdin_read(struct iox_loop *loop, int fd, unsigned events, void *arg)
{
	ssize_t n;

	(void)events;
	(void)arg;

	n = read(fd, stdin_buf + stdin_buflen,
	    sizeof(stdin_buf) - (size_t)stdin_buflen);
	if (n <= 0) {
		iox_loop_stop(loop);
		return;
	}
	stdin_buflen += (int)n;

	/* a color-query reply the outer terminal sends back unprompted by
	 * the user is routed to its window and kept away from the key
	 * parser, which would otherwise forward it as typed characters */
	stdin_osc_hold = stdin_osc_extract();

	stdin_drain(loop, 0);
	sync_prefix_timer(loop);
}

/* ---- micro-server event handling ---- */

/* seconds to wait for an mserver's ATTACH handshake before giving up.
 * a healthy server replies immediately; a wedged or dead one would
 * otherwise hang attach indefinitely (its socket lingers in the session
 * directory even after the server stops servicing it). */
#define MCONN_HANDSHAKE_TIMEOUT 5

/* how many messages may arrive ahead of the ATTACH_REPLY before the server
 * is treated as talking about something else entirely. A server sends at
 * most one presence event per other client, and the socket timeout above
 * bounds the wait regardless of this count. */
#define MCONN_HANDSHAKE_SKIP_MAX 8

/* ---- shared attach identity ----
 *
 * One attach process is one client, however many windows it connects to.
 * The id is the same on every connection so a server, and later a roster,
 * can tell "one client on eight windows" from "eight clients".
 *
 * client_role is what the servers granted us, not what we asked for. It is
 * recorded here and acted on from step 6 of the shared attach plan.
 */

static uint32_t client_id;		/* this process, on every window */
static char client_name[64];		/* "user@host", display only */
static long client_attached_since;	/* for the roster */
static int share_remote_clients;	/* connection count, remote sessions */
char share_marker[48];			/* see attach_ui.h */
int share_marker_foreign;		/* see attach_ui.h */

/* Whether this client votes on the window size.
 *
 * The client with the keyboard always does: it is the one working in the
 * window. A viewer does only if it was told to. */
static void
size_stance_update(void)
{
	uint8_t before = client_attach_flags;

	if (client_role == IPC_ROLE_WRITE || share_resize_negotiate)
		client_attach_flags &= (uint8_t)~IPC_ATTACH_F_SIZE_OBSERVE;
	else
		client_attach_flags |= IPC_ATTACH_F_SIZE_OBSERVE;

	if (client_attach_flags != before && mconn_count > 0) {
		role_announce();	/* carries the flags to every server */
		if (!(client_attach_flags & IPC_ATTACH_F_SIZE_OBSERVE))
			screen_fit_all_windows();
	}
}

/* a server told us our role changed.  every window of one client is
 * granted the same role, so the last message simply wins. */
static void
client_role_set(uint8_t role)
{
	if (role == client_role)
		return;
	client_role = role;
	size_stance_update();
	/* log_info() writes to stderr, which here is the screen: use the
	 * debug channel and let the notice tell the user */
	dbg_trace("role is now %s\n",
	    role == IPC_ROLE_VIEW ? "view-only" : "read-write");
	/* a server offered us the keyboard because the holder left, so
	 * become the recorded holder before anyone else does */
	if (role == IPC_ROLE_WRITE && !is_remote && session_name)
		sessdir_token_acquire(session_name, client_id, client_name);
	else if (role == IPC_ROLE_VIEW)
		sessdir_token_release();
	if (role == IPC_ROLE_WRITE)
		term_colors_send_all();
	notice_show(role == IPC_ROLE_VIEW
	    ? "view-only: the keyboard went to another client"
	    : "you have the keyboard");
	sync_keybinds_title();		/* the title carries the role */
	client_roster_update();
}

static void
client_identity_init(void)
{
	const char *user;
	char host[64];
	char raw[128];

	client_id = (uint32_t)getpid();
	client_attached_since = (long)time(NULL);

	user = getenv("USER");
	if (!user || !*user)
		user = getenv("LOGNAME");
	if (!user || !*user)
		user = "?";
	if (gethostname(host, sizeof(host)) < 0)
		host[0] = '\0';
	host[sizeof(host) - 1] = '\0';

	snprintf(raw, sizeof(raw), "%s@%s", user, host[0] ? host : "?");
	/* $USER is ours but not trustworthy: it is whatever the environment
	 * says, and this string is drawn on other people's screens. */
	str_sanitize(client_name, raw, sizeof(client_name));
}

/* the name this client's UI mode goes by in the roster */
static const char *
client_mode_name(void)
{
	switch (client_mode) {
	case CLIENT_MODE_TURBO:
		return "turbo";
	case CLIENT_MODE_MINIMAL:
		return "minimal";
	default:
		return "screen";
	}
}

/* Publish (or refresh) our roster entry.
 *
 * Nothing owns the session as a whole, so "who is attached" lives in the
 * session directory. Remote clients have no local session directory to
 * write into, so they are simply absent from it.
 */
static void
client_roster_update(void)
{
	struct sessdir_client me;

	if (is_remote || !session_name)
		return;
	memset(&me, 0, sizeof(me));
	me.client_id = client_id;
	me.pid = getpid();
	snprintf(me.name, sizeof(me.name), "%s", client_name);
	snprintf(me.role, sizeof(me.role), "%s",
	    client_role == IPC_ROLE_VIEW ? "view" : "write");
	snprintf(me.mode, sizeof(me.mode), "%s", client_mode_name());
	/* Coupling only means anything for a viewer: a writer is what is
	 * being followed, not something that follows. */
	snprintf(me.coupling, sizeof(me.coupling), "%s",
	    client_role == IPC_ROLE_WRITE ? "-" :
	    ((client_attach_flags & IPC_ATTACH_F_MIRROR) ? "mirror" : "free"));
	me.rows = content_rows;
	me.cols = content_cols;
	me.since = client_attached_since;
	sessdir_client_register(session_name, &me);
	share_marker_update();
}

/* Take the session over from the clients already attached.
 *
 * The token is an advisory lock held for the lifetime of the holding
 * process, so the only way to get it from a live client is for that client
 * to leave. Ask the others to detach, then wait for the lock to come free.
 * The wait is bounded, and blocking through it is safe: this only runs
 * before the event loop starts, so nothing else needs the time.
 *
 * Only tier-0 clients act on the message, since a client reached through a
 * broker does not read this session directory. A remote client therefore
 * keeps watching rather than being detached, and we stay read-only.
 *
 * Returns 0 when the token is ours, -1 when it is still held.
 */
#define TAKEOVER_WAIT_MS	1500
#define TAKEOVER_TRIES		8
#define TAKEOVER_DELAY_US	25000

static int
client_takeover(int wait_ms)
{
	int i;

	sessdir_kick_others(session_name, client_id, client_name, wait_ms);
	/* the lock goes with the process, so it is normally free the
	 * moment the last client is, but a client can also be on its way
	 * out without being the holder: keep asking for a moment */
	for (i = 0; i < TAKEOVER_TRIES; i++) {
		if (sessdir_token_acquire(session_name, client_id,
		    client_name) == 0)
			return 0;
		usleep(TAKEOVER_DELAY_US);
	}
	return -1;
}

/* Decide our role before attaching to anything.
 *
 * The keyboard is one thing per session, so the decision cannot be left to
 * each window: a client attaches to all of them, and two clients could
 * each win a different one. Whoever holds the session token asks for the
 * keyboard; everyone else asks to watch. The servers still enforce it,
 * which is what stops a client that lies about the token. */
static void
client_claim_role(int may_take_over, int takeover_wait_ms)
{
	char holder[64];

	if (is_remote || !session_name)
		return;			/* no local session directory */
	if (client_attach_flags & IPC_ATTACH_F_VIEW)
		return;			/* asked to watch: no claim to make */


	if (sessdir_token_acquire(session_name, client_id, client_name) == 0) {
		/* say so in the handshake: a server that already gave the
		 * keyboard to a client attaching alongside us has to hand
		 * it over, or the session ends up split window by window */
		client_attach_flags |= IPC_ATTACH_F_TOKEN;
		return;
	}

	/* Someone else holds it. Attaching to a session usually means
	 * wanting to work in it, not wanting to watch someone else work in
	 * it, so the client arriving takes it over and the ones already
	 * there detach. Three things say otherwise: -x, which asks to join
	 * them; a session put in multi-writer mode on purpose, where
	 * everyone types and displacing anybody would defeat the setting;
	 * and a caller that is not attaching at all, which is what
	 * may_take_over is for -- switching to a session is looking in on
	 * one, not arriving at it, and nobody expects a key that moves
	 * this client to end somebody else's.
	 */
	if (may_take_over && !share_join &&
	    sessdir_share_mode_get(session_name) !=
	    SESSDIR_SHARE_MULTI_WRITER) {
		if (client_takeover(takeover_wait_ms) == 0) {
			client_attach_flags |= IPC_ATTACH_F_TOKEN;
			return;
		}
		client_role = IPC_ROLE_VIEW;
		notice_show("attached read-only: the other client did not "
		    "detach");
		return;
	}

	/* Someone else holds it, so we expect view-only.  We still ask for
	 * the keyboard rather than declaring ourselves a viewer: that is
	 * what lets a server offer it to us when the holder detaches. */
	client_role = IPC_ROLE_VIEW;
	if (sessdir_token_holder(session_name, holder, sizeof(holder),
	    NULL) == 0 && holder[0]) {
		char msg[128];

		snprintf(msg, sizeof(msg),
		    "attached read-only: %s has the keyboard", holder);
		notice_show(msg);
	} else {
		notice_show("attached read-only: another client has "
		    "the keyboard");
	}
}

/* ---- passing the keyboard between clients ----
 *
 * Nothing owns the session, so one client tells another through a line in
 * the session directory (see sessdir_control.h). Each client reads it when
 * the directory changes and acts on what is addressed to it.
 *
 * The role itself is still granted by the servers. A client that has taken
 * the token announces it, and every server hands it the keyboard and
 * demotes whoever had it, so the client stepping down does not have to say
 * anything: it releases the lock and is told by the servers.
 */

static unsigned long ctl_seq_seen;	/* last control message acted on */
static unsigned long ctl_request_id;	/* client waiting for our answer */
static char ctl_request_name[64];

/* Ignore whatever the session was saying before we joined it.
 *
 * A kick or a grant is an instruction to whoever was there at the time,
 * and control.msg keeps the last one indefinitely, so a client that
 * arrives later must not act on it. The sequence is per session and each
 * one counts from 1, which is the other half of the reason this has to be
 * called on every join: comparing a new session's sequence against the
 * number reached in the old one otherwise decides by accident, and a stale
 * "kick everyone" is a message that ends the client.
 */
static void
ctl_seq_sync(void)
{
	struct sessdir_ctl m;

	ctl_seq_seen = 0;
	if (!is_remote && session_name &&
	    sessdir_ctl_read(session_name, &m) == 0)
		ctl_seq_seen = m.seq;
}

/* tell every server what we are claiming now */
static void
role_announce(void)
{
	uint8_t flags = client_attach_flags;
	int i;

	for (i = 0; i < mconn_count; i++)
		mconn_ipc_send(&mconns[i], IPC_MSG_ROLE_REQUEST, &flags, 1);
}

/* Hand the keyboard to another client.
 *
 * The lock is released before the message is posted, so the other client
 * finds it free the moment it hears. Our own demotion arrives from the
 * servers once that client announces the token, which is what keeps the
 * two of us from both believing we can type. */
static void
share_grant_to(unsigned long target, const char *who)
{
	char msg[128];

	if (!session_name || is_remote)
		return;
	sessdir_token_release();
	client_attach_flags &= (uint8_t)~IPC_ATTACH_F_TOKEN;
	sessdir_ctl_post(session_name, SESSDIR_CTL_GRANT, target, client_id,
	    client_name);
	if (ctl_request_id == target) {
		ctl_request_id = 0;
		ctl_request_name[0] = '\0';
	}
	snprintf(msg, sizeof(msg), "keyboard given to %s",
	    who && who[0] ? who : "another client");
	notice_show(msg);
}

/* Refuse a request for the keyboard. */
static void
share_deny(unsigned long target)
{
	if (!session_name || is_remote)
		return;
	sessdir_ctl_post(session_name, SESSDIR_CTL_DENY, target, client_id,
	    client_name);
	ctl_request_id = 0;
	ctl_request_name[0] = '\0';
	notice_show("request declined");
}

/* Ask whoever holds the keyboard to pass it here. */
static void
share_request(void)
{
	if (!session_name || is_remote)
		return;
	if (client_role == IPC_ROLE_WRITE) {
		notice_show("you already have the keyboard");
		return;
	}
	sessdir_ctl_post(session_name, SESSDIR_CTL_REQUEST, 0, client_id,
	    client_name);
	notice_show("asked for the keyboard");
}

static void
share_kick(unsigned long target, const char *who)
{
	char msg[128];

	if (!session_name || is_remote)
		return;
	sessdir_ctl_post(session_name, SESSDIR_CTL_KICK, target, client_id,
	    client_name);
	snprintf(msg, sizeof(msg), "asked %s to detach",
	    who && who[0] ? who : "the client");
	notice_show(msg);
}

/* Take the keyboard we were given.
 *
 * The client giving it up releases the lock before posting the message,
 * but a poll can still land in between, and on the forced path a command
 * posts the message without either client having acted yet. Retrying for a
 * moment is the difference between the keyboard moving and the session
 * being left with nobody able to type.
 */

#define CTL_CLAIM_TRIES		10
#define CTL_CLAIM_DELAY_MS	200

static int ctl_claim_tries;

static void share_claim_retry(struct iox_loop *lp, void *arg);

static void
share_claim_token(struct iox_loop *lp)
{
	if (!session_name || is_remote || ctl_claim_tries <= 0)
		return;
	if (sessdir_token_acquire(session_name, client_id, client_name) == 0) {
		ctl_claim_tries = 0;
		client_attach_flags |= IPC_ATTACH_F_TOKEN;
		role_announce();
		return;
	}
	if (--ctl_claim_tries > 0 && lp)
		iox_timer_add(lp, CTL_CLAIM_DELAY_MS, share_claim_retry, NULL);
	else if (ctl_claim_tries <= 0)
		notice_show("could not take the keyboard: still held");
}

static void
share_claim_retry(struct iox_loop *lp, void *arg)
{
	(void)arg;

	share_claim_token(lp);
}

/* Act on a control message, at most once each.
 *
 * Read on every session directory change, and on a timer when the watch is
 * unavailable, so passing the keyboard still works on a system that cannot
 * give us an inotify instance.
 */
static void
share_ctl_poll(struct iox_loop *lp)
{
	struct sessdir_ctl m;
	char msg[160];

	if (!session_name || is_remote)
		return;
	if (sessdir_ctl_read(session_name, &m) < 0)
		return;
	if (m.seq <= ctl_seq_seen)
		return;
	ctl_seq_seen = m.seq;

	switch (m.verb) {
	case SESSDIR_CTL_REQUEST:
		if (m.actor == client_id)
			break;			/* our own request */
		if (client_role != IPC_ROLE_WRITE)
			break;			/* not ours to give */
		ctl_request_id = m.actor;
		snprintf(ctl_request_name, sizeof(ctl_request_name), "%s",
		    m.name);
		snprintf(msg, sizeof(msg),
		    "%s wants the keyboard: share menu to answer", m.name);
		notice_show(msg);
		break;

	case SESSDIR_CTL_GRANT:
		if (m.target == client_id) {
			/* the client stepping down may not have let go
			 * yet, so keep trying for a moment */
			ctl_claim_tries = CTL_CLAIM_TRIES;
			share_claim_token(lp);
		} else if (sessdir_token_held()) {
			/* someone decided the keyboard goes elsewhere:
			 * let go, and let the servers demote us when the
			 * new holder announces itself */
			sessdir_token_release();
			client_attach_flags &= (uint8_t)~IPC_ATTACH_F_TOKEN;
			snprintf(msg, sizeof(msg), "keyboard passed to %s",
			    m.name[0] ? m.name : "another client");
			notice_show(msg);
		}
		break;

	case SESSDIR_CTL_DENY:
		if (m.target == client_id)
			notice_show("your request for the keyboard was "
			    "declined");
		break;

	case SESSDIR_CTL_KICK:
		/* target 0 is everyone but the client that posted it: one
		 * message displaces a whole session, which is what an
		 * attach taking over needs and what a kick addressed to a
		 * single client cannot do without a post per client */
		if (m.target == client_id ||
		    (m.target == 0 && m.actor != client_id)) {
			dbg_trace("detaching: kicked by %s\n", m.name);
			if (lp)
				iox_loop_stop(lp);
		}
		break;

	default:
		break;
	}
}

/* ---- presence ----
 *
 * Who else is attached, shown two ways: a notice when it changes, and a
 * field on the taskbar row for as long as it is true. The notice can be
 * missed; the marker cannot, which is the point. A session must not be
 * watchable without the people in it knowing.
 */

static char share_indicator_fmt[32] = "share:%ww+%vv%P";

/* share_resize_negotiate (declared above): whether a read-only client
 * takes part in deciding the window size.
 *
 * Off by default: a viewer with a small terminal would otherwise shrink
 * the window of the person actually working, who never asked to be
 * resized. Such a viewer crops instead. share.resize = negotiate opts in,
 * which is what screen -x does for every client. */

/* Is the focused window bigger than the room we have to draw it?
 *
 * Only possible for a client that opted out of sizing: everyone else gets
 * a window sized to fit. */
static int
view_clipped(void)
{
	if (!(client_attach_flags & IPC_ATTACH_F_SIZE_OBSERVE))
		return 0;
	if (!vt || !vt->buf)
		return 0;
	return vt_buf_rows(vt->buf) > content_rows ||
	    vt_buf_cols(vt->buf) > content_cols;
}

/* Recount the roster and rebuild the taskbar marker.
 *
 * share_marker is read by render_taskbar(), which draws it whatever the
 * user's taskbar format says, the same way the degraded-watch marker is
 * drawn. Configuration decides how it looks, not whether it appears.
 */

/* Minimal mode has no taskbar, so the marker lives in the terminal title
 * there, and the title is only rewritten when something asks. */
static void
share_marker_changed(int was_shared)
{
	if (taskbar_visible)
		return;
	if (was_shared != (share_marker[0] != '\0'))
		sync_keybinds_title();
}

static void
share_marker_update(void)
{
	struct sessdir_client list[SESSDIR_CLIENT_MAX];
	int n, i, writers = 0, viewers = 0, pending = 0;
	int was_shared = share_marker[0] != '\0';
	const char *p;
	size_t out = 0;

	share_marker[0] = '\0';
	share_marker_foreign = 0;
	if (is_remote) {
		/* no session directory to read: the servers told us how
		 * many connections they have, which is the same number.
		 * This client reached the session through a broker, so it
		 * is itself a foreign uid -- the marker is always colored
		 * as such once it is shown at all. */
		if (share_remote_clients > 1) {
			snprintf(share_marker, sizeof(share_marker),
			    "share:%d ", share_remote_clients);
			share_marker_foreign = 1;
		}
		share_writer_count = 1;	/* not visible from here; see above */
		share_marker_changed(was_shared);
		return;
	}
	if (!session_name) {
		share_writer_count = 1;
		share_marker_changed(was_shared);
		return;
	}
	n = sessdir_client_list(session_name, list, SESSDIR_CLIENT_MAX);
	if (n <= 1) {
		share_writer_count = 1;
		share_marker_changed(was_shared);
		return;		/* alone: nothing to say */
	}
	for (i = 0; i < n; i++) {
		/* a client knocking under an "ask" rule is neither: it sees
		 * nothing yet, and the owner should know it is there */
		if (list[i].pending)
			pending++;
		else if (strcmp(list[i].role, "write") == 0)
			writers++;
		else
			viewers++;
		/* who is empty only for a tier-0 (same-uid) attach.c
		 * client; any broker-relayed entry has it set. */
		if (list[i].who[0])
			share_marker_foreign = 1;
	}
	share_writer_count = writers;

	for (p = share_indicator_fmt; *p && out + 8 < sizeof(share_marker);
	    p++) {
		if (*p != '%') {
			share_marker[out++] = *p;
			continue;
		}
		switch (*++p) {
		case 'w':
			out += (size_t)snprintf(share_marker + out,
			    sizeof(share_marker) - out, "%d", writers);
			break;
		case 'v':
			out += (size_t)snprintf(share_marker + out,
			    sizeof(share_marker) - out, "%d", viewers);
			break;
		case 'n':
			out += (size_t)snprintf(share_marker + out,
			    sizeof(share_marker) - out, "%d", n);
			break;
		case 'p':
			out += (size_t)snprintf(share_marker + out,
			    sizeof(share_marker) - out, "%d", pending);
			break;
		case 'P':		/* the knock, only when there is one */
			if (pending > 0)
				out += (size_t)snprintf(share_marker + out,
				    sizeof(share_marker) - out, "+%d?",
				    pending);
			break;
		case '\0':
			p--;
			break;
		default:
			share_marker[out++] = *p;
			break;
		}
	}
	if (out + 1 < sizeof(share_marker))
		share_marker[out++] = ' ';
	share_marker[out] = '\0';

	/* A client that opted out of sizing sees whatever fits and crops
	 * the rest. Saying so is the difference between "the window is
	 * bigger than my terminal" and "this program is drawing wrong". */
	if (view_clipped() && out + 6 < sizeof(share_marker)) {
		memcpy(share_marker + out, "clip ", 6);
		out += 5;
	}
	taskbar_invalidate();
	need_taskbar = 1;
	share_marker_changed(was_shared);
}

/* A client arrived, left, or took the keyboard.
 *
 * One client holds one connection per window, so the same event arrives
 * once per window. Only the first is worth a notice. */
static void
share_client_event(const char *payload, uint32_t len)
{
	static uint8_t last_kind;
	static uint32_t last_id;
	static time_t last_at;
	uint8_t kind;
	uint32_t id;
	char name[64], msg[128];
	time_t now = time(NULL);

	if (len < 5)
		return;
	kind = (uint8_t)payload[0];
	id = ((uint32_t)(uint8_t)payload[1] << 24) |
	    ((uint32_t)(uint8_t)payload[2] << 16) |
	    ((uint32_t)(uint8_t)payload[3] << 8) |
	    (uint32_t)(uint8_t)payload[4];
	snprintf(name, sizeof(name), "%.*s", (int)(len - 5), payload + 5);

	share_marker_update();

	if (kind == last_kind && id == last_id && now - last_at < 3)
		return;			/* the same event from another window */
	last_kind = kind;
	last_id = id;
	last_at = now;

	switch (kind) {
	case IPC_CLIENT_JOIN:
		snprintf(msg, sizeof(msg), "%s attached",
		    name[0] ? name : "another client");
		break;
	case IPC_CLIENT_LEAVE:
		snprintf(msg, sizeof(msg), "%s detached",
		    name[0] ? name : "another client");
		break;
	case IPC_CLIENT_ROLE:
		snprintf(msg, sizeof(msg), "%s changed role",
		    name[0] ? name : "another client");
		break;
	default:
		return;
	}
	notice_show(msg);		/* sanitizes the name it is given */
}

/* ---- mirroring the client that has the keyboard ----
 *
 * A viewer that is watching someone work wants to see what they see, not
 * navigate on its own. The client with the keyboard publishes its focused
 * window and its layout into the session directory; a mirroring viewer
 * follows both. Only the keyboard holder writes, so there is nobody to
 * contend with.
 */

static uint32_t published_focus;
static time_t layout_saved_at;
static time_t mirror_layout_mtime;
static unsigned long mirror_layout_gen;	/* 13-d: the generation this
						 * process last applied or
						 * saved, so a shared-display
						 * writer can tell whether it
						 * has caught up */

#define LAYOUT_SAVE_INTERVAL	1	/* seconds between published saves */

/* 13-d: multi-writer plus share.display=shared means every writer also
 * follows the shared layout and focus, on top of a VIEW-role client's own
 * -v/--free choice (IPC_ATTACH_F_MIRROR), which does not apply to a
 * writer -- a writer never sets that flag, so this is a separate path
 * rather than an extension of it. Meaningless outside multi-writer mode:
 * a lone writer has nothing to follow. */
static int
mirror_display_shared(void)
{
	return !is_remote && session_name &&
	    sessdir_share_mode_get(session_name) ==
	    SESSDIR_SHARE_MULTI_WRITER &&
	    sessdir_share_display_get(session_name) ==
	    SESSDIR_SHARE_DISPLAY_SHARED;
}

static int
mirror_following(void)
{
	if (is_remote || !session_name)
		return 0;
	if (client_role == IPC_ROLE_WRITE)
		return mirror_display_shared();
	return (client_attach_flags & IPC_ATTACH_F_MIRROR) != 0;
}

static void
layout_file_path(char *buf, size_t bufsz)
{
	char *dir;

	buf[0] = '\0';
	dir = sessdir_session_path(session_name);
	if (!dir)
		return;
	snprintf(buf, bufsz, "%s/layout", dir);
	free(dir);
}

/* Record that this process's own view is current with what is on disk,
 * so mirror_sync() does not treat this process's own write (or its own
 * just-applied import) as a newer change still waiting to be picked up. */
static void
mirror_layout_mark_current(void)
{
	char path[PATH_MAX];
	struct stat sb;

	layout_file_path(path, sizeof(path));
	if (path[0] && stat(path, &sb) == 0)
		mirror_layout_mtime = sb.st_mtime;
	mirror_layout_gen = sessdir_layout_generation(session_name);
}

/* Apply whatever is currently on disk to this process's own live tiling
 * state -- the half of mirror_sync() that a shared-display writer also
 * needs when catching up on a newer generation before publishing its own
 * change (mirror_publish()), not just a MIRROR-coupled viewer following
 * along (mirror_sync()). */
static void
mirror_apply_layout(void)
{
	/* a not-yet-published local edit (layout_dirty) must not be
	 * clobbered by importing the disk tree out from under it --
	 * tile_import_tree()/turbo_apply_layout() replace this process's
	 * live tiling state outright, and the pending edit lives only
	 * there until it is saved. Skipping here just defers catching up
	 * until this writer is no longer dirty. */
	if (layout_dirty)
		return;

	if (client_mode == CLIENT_MODE_TURBO) {
		turbo_apply_layout(session_name);
		turbo_need_full = 1;
	} else if (screen_apply_layout(session_name) == 0) {
		overlay_repaint_fn = tiled_repaint;
		tile_each_pane(tilemgr, tiled_resize_pane_cb, NULL);
		tile_need_full = 1;
	}
	need_render = 1;
	need_taskbar = 1;
}

/* Publish what we are looking at, so a mirroring viewer can follow.
 *
 * Called once per main-loop pass rather than from each of the places that
 * can change focus or layout, which is why the focus is compared and the
 * save is rate-limited instead of being written on every keystroke.
 */
static void
mirror_publish(void)
{
	struct sessdir_state *st;
	time_t now;

	if (is_remote || !session_name || client_role != IPC_ROLE_WRITE)
		return;

	if (watching && watched_id && watched_id != published_focus) {
		st = sessdir_state_open(session_name);
		if (st) {
			if (sessdir_state_set_focus(st,
			    (pid_t)watched_id) == 0)
				published_focus = watched_id;
			sessdir_state_close(st);
		}
	}

	if (!layout_dirty)
		return;
	now = time(NULL);
	if (now - layout_saved_at < LAYOUT_SAVE_INTERVAL)
		return;			/* a drag would write continuously */

	/* 13-d: a shared-display writer's pending edit is exported as-is
	 * here (last-writer-wins on disk, same as single-writer mode --
	 * this is not a merge). mirror_apply_layout() refuses to catch up
	 * on a newer generation while layout_dirty is set, precisely to
	 * avoid discarding this edit; catching up on another writer's
	 * change happens separately, via mirror_sync()'s own timer, in
	 * whatever gap this writer is not dirty. */
	layout_saved_at = now;
	layout_dirty = 0;
	if (client_mode == CLIENT_MODE_TURBO)
		turbo_save_layout(session_name);
	else if (tilemgr)
		screen_save_layout(session_name);
	mirror_layout_mark_current();
}

/* Follow the published focus and layout. */
static void
mirror_sync(void)
{
	struct sessdir_state *st;
	char path[PATH_MAX];
	struct stat sb;
	pid_t focus = 0;

	if (!mirror_following())
		return;

	st = sessdir_state_open(session_name);
	if (st) {
		focus = sessdir_state_focus(st);
		sessdir_state_close(st);
	}
	if (focus > 0 && (uint32_t)focus != watched_id &&
	    mconn_find_by_pid(focus))
		micro_select_window((uint32_t)focus);

	/* the layout file is rewritten rather than appended to, so its
	 * modification time is enough to know there is something new */
	layout_file_path(path, sizeof(path));
	if (!path[0] || stat(path, &sb) < 0)
		return;
	if (sb.st_mtime == mirror_layout_mtime)
		return;
	mirror_layout_mtime = sb.st_mtime;
	mirror_layout_gen = sessdir_layout_generation(session_name);

	mirror_apply_layout();
}

/* ---- what the share menu asks of us ---- */

unsigned long
share_self_id(void)
{
	return client_id;
}

int
share_self_has_keyboard(void)
{
	return client_role == IPC_ROLE_WRITE;
}

unsigned long
share_pending_request(void)
{
	return ctl_request_id;
}

void
share_menu_grant(unsigned long target, const char *who)
{
	share_grant_to(target, who);
}

void
share_menu_deny(unsigned long target)
{
	share_deny(target);
}

void
share_menu_request(void)
{
	share_request();
}

void
share_menu_kick(unsigned long target, const char *who)
{
	share_kick(target, who);
}

void
share_menu_toggle_lock(void)
{
	int locked;

	if (!session_name || is_remote)
		return;
	locked = !sessdir_share_locked(session_name);
	sessdir_share_set_locked(session_name, locked);
	notice_show(locked ? "session locked against new clients"
	    : "session open to new clients");
}

int
share_menu_locked(void)
{
	if (!session_name || is_remote)
		return 0;
	return sessdir_share_locked(session_name);
}

/* poll intervals used when there is no directory watch: passing the
 * keyboard can wait a second, but a viewer following someone's focus
 * cannot without looking broken. */
#define SHARE_CTL_POLL_MS	1000
#define MIRROR_POLL_MS		250

static void
share_ctl_timer(struct iox_loop *lp, void *arg)
{
	(void)arg;

	share_ctl_poll(lp);
	share_marker_update();
	mirror_sync();
	if (lp)
		iox_timer_add(lp, mirror_following() ? MIRROR_POLL_MS
		    : SHARE_CTL_POLL_MS, share_ctl_timer, NULL);
}

static void
share_ctl_timer_arm(struct iox_loop *lp)
{
	if (lp)
		iox_timer_add(lp, SHARE_CTL_POLL_MS, share_ctl_timer, NULL);
}

/* bound blocking I/O on a socket. secs == 0 restores indefinite blocking,
 * which we do once the handshake succeeds so the steady-state event loop
 * is never tripped by a slow but live peer. */
static void
sock_set_timeout(int fd, int secs)
{
	struct timeval tv;

	tv.tv_sec = secs;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* connect to all mservers in the session directory, creating cwin
 * entries for each new connection at the server's current VT size.
 * the caller is responsible for resizing to the desired size afterward.
 * returns number of new connections. */
static int
mconn_discover(struct iox_loop *lp)
{
	pid_t pids[CLIENT_WIN_MAX];
	int n, i, added = 0;

	sessdir_cleanup_stale(session_name);
	n = sessdir_list_servers(session_name, pids, CLIENT_WIN_MAX);
	if (n < 0)
		return 0;

	for (i = 0; i < n; i++) {
		char *dir, *title;
		char path[PATH_MAX];
		int fd;
		int srv_rows = 24, srv_cols = 80;
		uint32_t rtype, rlen;
		char rbuf[64];

		if (mconn_find_by_pid(pids[i]))
			continue;

		dir = sessdir_server_path(session_name, pids[i]);
		if (!dir)
			continue;
		if (snprintf(path, sizeof(path), "%s/socket", dir)
		    >= (int)sizeof(path)) {
			free(dir);
			continue;
		}
		free(dir);

		fd = ipc_connect(path);
		if (fd < 0)
			continue;

		/* a wedged or dead-but-stale mserver accepts the connection
		 * into its backlog but never replies; bound the handshake so
		 * one bad window cannot hang the whole attach. */
		sock_set_timeout(fd, MCONN_HANDSHAKE_TIMEOUT);

		/* send ATTACH carrying our content-area size so the server
		 * resizes and generates the replay at that size (avoids a
		 * blank/garbled pane when the server's size differs from
		 * ours), plus who we are and the role we want.  receive
		 * ATTACH_REPLY with the resulting VT size and the role we
		 * were actually granted. */
		{
			struct ipc_attach at;
			uint8_t abuf[128];
			int an, cpw, cph;

			at.rows = (uint16_t)content_rows;
			at.cols = (uint16_t)content_cols;
			at.flags = client_attach_flags;
			at.client_id = client_id;
			at.name = client_name;
			at.name_len = (uint16_t)strlen(client_name);
			outer_cell_px(&cpw, &cph);
			at.cell_pw = (uint16_t)cpw;
			at.cell_ph = (uint16_t)cph;
			an = ipc_attach_encode(&at, abuf, sizeof(abuf));
			if (an < 0 ||
			    ipc_msg_send(fd, IPC_MSG_ATTACH, abuf,
			    (uint32_t)an) < 0) {
				ipc_close(fd);
				continue;
			}
		}
		/* The reply comes first, but a server can have something
		 * else queued to us by the time it answers: an older one
		 * announces a role change to every client the moment our
		 * token claim demotes somebody, this connection included.
		 * Read past what arrives ahead of the reply rather than
		 * calling the window unresponsive and losing it. Nothing
		 * skipped here is needed, since the reply and the replay
		 * that follows carry the state it described.
		 */
		{
			int skipped;

			for (skipped = 0; skipped <= MCONN_HANDSHAKE_SKIP_MAX;
			    skipped++) {
				if (ipc_msg_recv(fd, &rtype, rbuf,
				    sizeof(rbuf), &rlen) != 0) {
					rtype = 0;
					break;
				}
				if (rtype == IPC_MSG_ATTACH_REPLY)
					break;
			}
		}
		if (rtype != IPC_MSG_ATTACH_REPLY) {
			/* unresponsive: skip this window rather than hang.
			 * the other windows still attach normally. */
			log_warn("window %ld not responding, skipping",
			    (long)pids[i]);
			ipc_close(fd);
			continue;
		}
		{
			struct ipc_attach_reply rep;

			/* an old server replies with an ipc_size, which
			 * decodes here with role 0, meaning WRITE: what it
			 * would in fact give us. */
			if (ipc_attach_reply_decode(&rep,
			    (const uint8_t *)rbuf, (int)rlen) >= 0) {
				if (rep.rows > 0 && rep.cols > 0) {
					srv_rows = rep.rows;
					srv_cols = rep.cols;
				}
				/* asked to type and was refused: say so
				 * once, rather than leaving the user to
				 * work it out from keys doing nothing */
				if (rep.role != IPC_ROLE_WRITE &&
				    client_role == IPC_ROLE_WRITE &&
				    !(client_attach_flags & IPC_ATTACH_F_VIEW))
					notice_show("attached read-only: "
					    "another client has the keyboard");
				client_role = rep.role;
				if (rep.nclients > share_remote_clients)
					share_remote_clients = rep.nclients;
			}
		}

		/* live server: restore blocking I/O for the event loop */
		sock_set_timeout(fd, 0);

		title = sessdir_read_file(session_name, pids[i], "title");
		mconn_add(lp, pids[i], fd, title);
		cwin_add_sized((uint32_t)pids[i], srv_rows, srv_cols);
		free(title);
		added++;
	}

	/* remove connections for dead servers */
	for (i = mconn_count - 1; i >= 0; i--) {
		int j, found = 0;

		for (j = 0; j < n; j++) {
			if (mconns[i].pid == pids[j]) {
				found = 1;
				break;
			}
		}
		if (!found) {
			cwin_remove((uint32_t)mconns[i].pid);
			mconn_remove(lp, mconns[i].pid);
		}
	}

	return added;
}

/* ---- remote proxy helpers ---- */

static int
start_proxy(const char *user, const char *host, const char *rsession)
{
	int sv[2];
	pid_t pid;
	char dest[384];

	if (user)
		snprintf(dest, sizeof(dest), "%s@%s", user, host);
	else
		snprintf(dest, sizeof(dest), "%s", host);

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		return -1;

	pid = fork();
	if (pid < 0) {
		close(sv[0]);
		close(sv[1]);
		return -1;
	}

	if (pid == 0) {
		/* child: wire sv[1] to stdin/stdout, exec ssh */
		close(sv[0]);
		dup2(sv[1], STDIN_FILENO);
		dup2(sv[1], STDOUT_FILENO);
		if (sv[1] > STDERR_FILENO)
			close(sv[1]);
		lu_umask_restore();
		execlp("ssh", "ssh", "-T", "-o", "BatchMode=yes",
		    dest, "lumi", "proxy", "-s", rsession, NULL);
		_exit(127);
	}

	/* parent */
	close(sv[1]);
	rproxy_pid = pid;
	rproxy_fd = sv[0];
	return sv[0];
}

/* decode a hex string of exactly `n` bytes into out.  returns 0 on
 * success, -1 if the input is malformed or the wrong length. */
static int
hex_decode(const char *hex, uint8_t *out, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		int hi = hex[i * 2], lo = hex[i * 2 + 1];

		if (!isxdigit(hi) || !isxdigit(lo))
			return -1;
		hi = (hi <= '9') ? hi - '0' : (tolower(hi) - 'a' + 10);
		lo = (lo <= '9') ? lo - '0' : (tolower(lo) - 'a' + 10);
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	if (hex[n * 2] != '\0' && hex[n * 2] != '\n')
		return -1;
	return 0;
}

/* Build ~/.config/lumi/<name> (honoring XDG_CONFIG_HOME) into buf, creating
 * the directory if needed.  Returns 0 on success, -1 on no home dir,
 * truncation, or a directory that cannot be created. */
static int
lumi_config_path(char *buf, size_t sz, const char *name)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	char dir[256];
	int n;

	if (xdg && *xdg)
		n = snprintf(dir, sizeof(dir), "%s/lumi", xdg);
	else if (home && *home)
		n = snprintf(dir, sizeof(dir), "%s/.config/lumi", home);
	else
		return -1;
	if (n <= 0 || (size_t)n >= sizeof(dir))
		return -1;

	if (mkdir(dir, 0700) != 0 && errno != EEXIST)
		return -1;

	n = snprintf(buf, sz, "%s/%s", dir, name);
	return (n > 0 && (size_t)n < sz) ? 0 : -1;
}

/* Server-identity verification state, carried through the crypto handshake.
 * The verify callback fires mid-handshake and cannot block on a human, so it
 * only records a verdict; an UNKNOWN host is confirmed by an interactive
 * prompt after the handshake completes (see net_connect). */
struct host_verify {
	char known_hosts[256];	/* path to ~/.config/lumi/known_hosts */
	char host[128];		/* lookup key: hostname, or "localhost" */
	const uint8_t *expected; /* out-of-band pubkey, or NULL for blind TOFU */
	int result;		/* KS_HOST_*, or -1 if the server presented none */
	uint8_t presented[32];	/* the key the server actually presented */
	uint8_t stored[32];	/* the previously pinned key, on KS_HOST_CHANGED */
};

/* nc_crypto verify_peer callback.  Compares the server's presented identity
 * key against the out-of-band expectation and the known_hosts store, and
 * records the verdict.  Returns 0 to let the handshake proceed (MATCH or a
 * first-contact UNKNOWN, confirmed later), non-zero to refuse it outright (no
 * key, out-of-band mismatch, or a changed pinned key). */
static int
host_verify_cb(void *ctx, const uint8_t *peer_static_pk)
{
	struct host_verify *hv = ctx;

	if (!peer_static_pk) {
		hv->result = -1;
		return -1;
	}
	memcpy(hv->presented, peer_static_pk, 32);

	/* The bootstrap channel (ssh, or the local session dir) already told
	 * us which key to expect.  A different key on the UDP path is a MITM. */
	if (hv->expected && memcmp(hv->expected, peer_static_pk, 32) != 0) {
		hv->result = KS_HOST_CHANGED;
		return -1;
	}

	hv->result = ks_known_host(hv->known_hosts, hv->host, peer_static_pk,
	    hv->stored);
	if (hv->result == KS_HOST_CHANGED)
		return -1;
	return 0;
}

/* Ask the user, on the still-cooked terminal, whether to trust a server's key
 * on first contact.  Returns 0 to accept, -1 to decline. */
static int
host_verify_prompt(const struct host_verify *hv)
{
	char fp[65], line[16];

	ks_hex_encode(fp, hv->presented, 32);
	fprintf(stderr,
	    "The identity of host '%s' is not established.\n"
	    "Its public key fingerprint is:\n  %s\n"
	    "Trust this key and continue connecting? (yes/no) ",
	    hv->host, fp);
	fflush(stderr);

	if (!fgets(line, sizeof(line), stdin))
		return -1;
	if (strcmp(line, "yes\n") == 0 || strcmp(line, "y\n") == 0)
		return 0;
	fprintf(stderr, "Host key not accepted; aborting.\n");
	return -1;
}

/* Wrap fd in an encrypted netchan transport toward peer, authenticated by
 * psk, and run the handshake.  Takes ownership of fd (closed on failure).
 * When hv is non-NULL, verify the server's long-term identity key: the
 * handshake refuses a changed or missing key, and a first-contact key is
 * confirmed by an interactive prompt before it is pinned.  Sets rnet on
 * success.  Returns 0 on success, -1 on error. */
static int
net_connect(int fd, const struct nc_addr *peer, const uint8_t *psk,
    struct host_verify *hv, const struct ipc_netchan_userauth *ua)
{
	struct ipc_netchan_auth auth = { .psk = psk };

	if (hv) {
		auth.verify_peer = host_verify_cb;
		auth.verify_ctx = hv;
		auth.require_peer_static = 1;
	}
	auth.userauth = ua;

	rnet = ipc_transport_netchan_new_crypto_auth(fd, 0, peer, &auth);
	if (!rnet) {
		close(fd);
		return -1;
	}
	if (ipc_transport_netchan_establish(rnet, 5000) != 0) {
		if (hv && hv->result == KS_HOST_CHANGED) {
			char now[65], was[65];

			ks_hex_encode(now, hv->presented, 32);
			ks_hex_encode(was, hv->stored, 32);
			fprintf(stderr,
			    "WARNING: identity key for host '%s' has changed!\n"
			    "  expected: %s\n  presented: %s\n"
			    "This could be a man-in-the-middle attack. "
			    "Refusing to connect.\n", hv->host, was, now);
		} else if (hv && hv->result == -1) {
			fprintf(stderr,
			    "Host '%s' presented no identity key; refusing "
			    "(-V requires one).\n", hv->host);
		}
		ipc_transport_free(rnet);
		rnet = NULL;
		return -1;
	}

	/* First contact: confirm the key with the user, then pin it. */
	if (hv && hv->result == KS_HOST_UNKNOWN) {
		if (host_verify_prompt(hv) != 0 ||
		    ks_known_host_add(hv->known_hosts, hv->host,
		    hv->presented) != 0) {
			ipc_transport_free(rnet);
			rnet = NULL;
			return -1;
		}
	}
	return 0;
}

/* Fill hv for a connection to `host`, using `expected` as the out-of-band
 * key if non-NULL.  Returns 0 on success, -1 if the config path cannot be
 * built. */
static int
host_verify_prepare(struct host_verify *hv, const char *host,
    const uint8_t *expected)
{
	memset(hv, 0, sizeof(*hv));
	if (lumi_config_path(hv->known_hosts, sizeof(hv->known_hosts),
	    "known_hosts") != 0)
		return -1;
	snprintf(hv->host, sizeof(hv->host), "%s", host);
	hv->expected = expected;
	return 0;
}

/* Connect to a lumi-net-proxy over an encrypted netchan link.  Reads the
 * endpoint the proxy published as "net-addr" and the pre-shared key it
 * published as "net-key" in the local session directory, dials the
 * endpoint on the loopback interface, and runs the handshake.  Sets rnet
 * on success.  Returns 0 on success, -1 on error.  Cross-host discovery
 * (learning the remote endpoint and key over ssh) is a later step; today
 * this attaches to a net-proxy bridging a session on this host. */
static int
start_net_proxy(const char *session, int verify)
{
	char *addr, *key, *hostkey = NULL;
	uint8_t psk[32], host_pk[32];
	struct host_verify hv, *hvp = NULL;
	struct sockaddr_in sin;
	struct nc_addr peer;
	int port = 0, fd;

	key = sessdir_read_session_file(session, "net-key");
	if (!key)
		return -1;
	if (hex_decode(key, psk, sizeof(psk)) != 0) {
		free(key);
		return -1;
	}
	free(key);

	if (verify) {
		hostkey = sessdir_read_session_file(session, "net-hostkey");
		if (!hostkey || hex_decode(hostkey, host_pk,
		    sizeof(host_pk)) != 0) {
			fprintf(stderr, "lumi-attach: net-proxy for '%s' "
			    "published no host key (-k needed)\n", session);
			free(hostkey);
			return -1;
		}
		free(hostkey);
		if (host_verify_prepare(&hv, "localhost", host_pk) != 0)
			return -1;
		hvp = &hv;
	}

	addr = sessdir_read_session_file(session, "net-addr");
	if (!addr)
		return -1;
	if (sscanf(addr, "udp %d", &port) != 1 || port <= 0) {
		free(addr);
		return -1;
	}
	free(addr);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin.sin_port = htons((uint16_t)port);
	if (nc_udp_from_sockaddr(&peer, (struct sockaddr *)&sin,
	    sizeof(sin)) != 0) {
		close(fd);
		return -1;
	}

	return net_connect(fd, &peer, psk, hvp, NULL);
}

/* Reach a lumi-net-proxy on another host.  Runs `lumi net-proxy -d` there
 * over ssh, which starts (or would start) the proxy, then reports its UDP
 * port and pre-shared key on one stdout line before detaching.  The key
 * travels inside the ssh channel, which authenticates the user and
 * encrypts the transfer.  The endpoint is then dialed directly, so window
 * I/O flows over the encrypted netchan link rather than through ssh.
 * Returns 0 on success, -1 on error. */
static int
ssh_capture_endpoint(const char *user, const char *host, const char *rsession,
    int *port, uint8_t *psk, uint8_t *host_pk, int *have_host_pk)
{
	int pfd[2];
	pid_t pid;
	char dest[384], line[256], hex[65], hkhex[65];
	size_t off = 0;
	int want_hostkey = (host_pk != NULL);

	if (have_host_pk)
		*have_host_pk = 0;

	if (user)
		snprintf(dest, sizeof(dest), "%s@%s", user, host);
	else
		snprintf(dest, sizeof(dest), "%s", host);

	if (pipe(pfd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		if (pfd[1] > STDERR_FILENO)
			close(pfd[1]);
		lu_umask_restore();
		/* -k makes the remote proxy advertise its identity key as a
		 * third report field, which we pin below. */
		if (want_hostkey)
			execlp("ssh", "ssh", "-T", "-o", "BatchMode=yes", dest,
			    "lumi", "net-proxy", "-s", rsession, "-b",
			    "0.0.0.0", "-d", "-k", NULL);
		else
			execlp("ssh", "ssh", "-T", "-o", "BatchMode=yes", dest,
			    "lumi", "net-proxy", "-s", rsession, "-b",
			    "0.0.0.0", "-d", NULL);
		_exit(127);
	}

	close(pfd[1]);
	while (off < sizeof(line) - 1) {
		ssize_t r = read(pfd[0], line + off, sizeof(line) - 1 - off);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			break;
		off += (size_t)r;
		if (memchr(line, '\n', off))
			break;
	}
	close(pfd[0]);
	waitpid(pid, NULL, 0);
	line[off] = '\0';

	if (want_hostkey) {
		if (sscanf(line, "udp %d %64s %64s", port, hex, hkhex) != 3 ||
		    *port <= 0)
			return -1;
		if (hex_decode(hkhex, host_pk, 32) != 0)
			return -1;
		*have_host_pk = 1;
	} else if (sscanf(line, "udp %d %64s", port, hex) != 2 || *port <= 0) {
		return -1;
	}
	return hex_decode(hex, psk, 32);
}

static int
start_net_proxy_ssh(const char *user, const char *host, const char *rsession,
    int verify)
{
	uint8_t psk[32], host_pk[32];
	struct host_verify hv, *hvp = NULL;
	struct addrinfo hints, *res = NULL;
	struct sockaddr_in sin;
	struct nc_addr peer;
	int port = 0, fd, have_host_pk = 0;

	if (ssh_capture_endpoint(user, host, rsession, &port, psk,
	    verify ? host_pk : NULL, &have_host_pk) != 0)
		return -1;

	if (verify) {
		if (!have_host_pk) {
			fprintf(stderr, "lumi-attach: remote net-proxy did not "
			    "advertise a host key\n");
			return -1;
		}
		if (host_verify_prepare(&hv, host, host_pk) != 0)
			return -1;
		hvp = &hv;
	}

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
		return -1;
	memcpy(&sin, res->ai_addr, sizeof(sin));
	freeaddrinfo(res);
	sin.sin_port = htons((uint16_t)port);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	if (nc_udp_from_sockaddr(&peer, (struct sockaddr *)&sin,
	    sizeof(sin)) != 0) {
		close(fd);
		return -1;
	}
	return net_connect(fd, &peer, psk, hvp, NULL);
}

/* ---- direct-connect: dial a listening net-proxy and log in over netchan ---- */

/* Read a line from the terminal with echo suppressed (for passphrases and
 * passwords).  Returns 0 on success, -1 on error; the newline is stripped. */
static int
prompt_hidden(const char *msg, char *out, size_t sz)
{
	struct termios old, raw;
	int have_tty;

	fputs(msg, stderr);
	fflush(stderr);

	have_tty = isatty(STDIN_FILENO);
	if (have_tty) {
		if (tcgetattr(STDIN_FILENO, &old) != 0) {
			have_tty = 0;
		} else {
			raw = old;
			raw.c_lflag &= ~(tcflag_t)ECHO;
			tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
		}
	}
	if (!fgets(out, (int)sz, stdin)) {
		if (have_tty) {
			tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
			fputc('\n', stderr);
		}
		return -1;
	}
	if (have_tty) {
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
		fputc('\n', stderr);
	}
	out[strcspn(out, "\n")] = '\0';
	return 0;
}

/* Client credentials for the userauth phase.  The key is loaded (and its
 * passphrase collected) up front so get_key returns instantly and cannot race
 * the handshake deadline; the password is prompted on demand. */
struct direct_cred {
	int	have_key;
	uint8_t	sk[64];
	uint8_t	pk[32];
};

static int
direct_get_key(void *ctx, uint8_t sk[64], uint8_t pk[32])
{
	struct direct_cred *d = ctx;

	if (!d->have_key)
		return -1;
	memcpy(sk, d->sk, 64);
	memcpy(pk, d->pk, 32);
	return 0;
}

static int
direct_get_password(void *ctx, char *buf, size_t sz)
{
	(void)ctx;
	return prompt_hidden("Password: ", buf, sz);
}

/* Load ~/.config/lumi/id_netchan into d, prompting for its passphrase if the
 * file is sealed.  A missing key is not an error: d->have_key stays 0 and the
 * login falls back to a password.  Returns 0 on success, -1 on a real error
 * (bad passphrase, unreadable path). */
static int
load_client_key(struct direct_cred *d)
{
	char path[256], pass[256];
	int r;

	d->have_key = 0;
	if (lumi_config_path(path, sizeof(path), "id_netchan") != 0)
		return -1;
	if (access(path, R_OK) != 0)
		return 0;			/* no key: password only */

	if (ks_keyfile_encrypted(path)) {
		if (prompt_hidden("Key passphrase: ", pass, sizeof(pass)) != 0)
			return -1;
	} else {
		pass[0] = '\0';
	}
	r = ks_keyfile_load(path, pass, d->sk, d->pk);
	memset(pass, 0, sizeof(pass));
	if (r == -2) {
		fprintf(stderr, "lumi-attach: wrong key passphrase\n");
		return -1;
	}
	if (r != 0) {
		fprintf(stderr, "lumi-attach: cannot read %s\n", path);
		return -1;
	}
	d->have_key = 1;
	return 0;
}

/* Parse lumi://[user@]host:port/session.  Empty fields (except session) are
 * allowed; user defaults are applied by the caller.  Returns 0 on success. */
static int
parse_lumi_url(const char *url, char *user, size_t usz, char *host, size_t hsz,
    int *port, char *session, size_t ssz)
{
	const char *p, *at, *slash, *hoststart, *colon, *sess;
	size_t ul, hl;

	if (strncmp(url, "lumi://", 7) != 0)
		return -1;
	p = url + 7;
	slash = strchr(p, '/');
	if (!slash)
		return -1;
	at = memchr(p, '@', (size_t)(slash - p));
	hoststart = p;
	if (at) {
		ul = (size_t)(at - p);
		if (ul >= usz)
			return -1;
		memcpy(user, p, ul);
		user[ul] = '\0';
		hoststart = at + 1;
	} else {
		user[0] = '\0';
	}

	colon = memchr(hoststart, ':', (size_t)(slash - hoststart));
	if (!colon)
		return -1;
	hl = (size_t)(colon - hoststart);
	if (hl == 0 || hl >= hsz)
		return -1;
	memcpy(host, hoststart, hl);
	host[hl] = '\0';

	*port = atoi(colon + 1);
	if (*port <= 0 || *port > 65535)
		return -1;

	sess = slash + 1;
	if (*sess == '\0' || strlen(sess) >= ssz)
		return -1;
	snprintf(session, ssz, "%s", sess);
	return 0;
}

/*
 * Direct-connect: dial a persistently-listening net-proxy at the URL and log
 * in over netchan with no ssh bootstrap.  The connection is encrypted, the
 * server is pinned by its host key (known_hosts TOFU), and the user proves
 * identity with the id_netchan key or a password.  Sets session_name and rnet
 * on success.  Returns 0 on success, -1 on error.
 */
static int
start_net_proxy_direct(const char *url)
{
	char user[NC_AUTH_MAX_USER + 1], host[128], session[128];
	struct direct_cred cred;
	struct ipc_netchan_userauth ua;
	struct host_verify hv;
	struct addrinfo hints, *res = NULL;
	struct sockaddr_in sin;
	struct nc_addr peer;
	int port = 0, fd;

	if (parse_lumi_url(url, user, sizeof(user), host, sizeof(host), &port,
	    session, sizeof(session)) != 0) {
		fprintf(stderr, "lumi-attach: malformed URL '%s' "
		    "(expected lumi://[user@]host:port/session)\n", url);
		return -1;
	}
	if (user[0] == '\0') {
		const char *env = getenv("USER");

		if (!env || !*env) {
			fprintf(stderr, "lumi-attach: no user in URL and $USER "
			    "unset\n");
			return -1;
		}
		snprintf(user, sizeof(user), "%s", env);
	}

	free(session_name);
	session_name = strdup(session);
	if (!session_name)
		return -1;

	if (load_client_key(&cred) != 0)
		return -1;

	if (host_verify_prepare(&hv, host, NULL) != 0)
		return -1;

	memset(&ua, 0, sizeof(ua));
	ua.user = user;
	ua.get_key = direct_get_key;
	ua.get_password = direct_get_password;
	ua.cred_ctx = &cred;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
		fprintf(stderr, "lumi-attach: cannot resolve '%s'\n", host);
		return -1;
	}
	memcpy(&sin, res->ai_addr, sizeof(sin));
	freeaddrinfo(res);
	sin.sin_port = htons((uint16_t)port);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	if (nc_udp_from_sockaddr(&peer, (struct sockaddr *)&sin,
	    sizeof(sin)) != 0) {
		close(fd);
		return -1;
	}
	return net_connect(fd, &peer, NULL, &hv, &ua);
}

/* dispatch one decoded proxy envelope (window_id + type + payload) to the
 * client's window handlers.  shared by the SSH-pipe reader (on_proxy_read)
 * and the netchan reader (net_pump_and_drain). */
static void
proxy_dispatch(struct iox_loop *lp, uint32_t window_id, uint32_t type,
    const char *buf, uint32_t len)
{
	if (window_id == 0) {
		/* proxy control messages */
		const uint8_t *p = (const uint8_t *)buf;

		switch (type) {
		case IPC_MSG_PROXY_WIN_ADDED:
			if (len >= 9) {
				uint32_t wid;
				uint16_t rows, cols;
				uint8_t tlen;
				char title[128];

				memcpy(&wid, p, 4);
				wid = BE32(wid);
				memcpy(&rows, p + 4, 2);
				rows = BE16(rows);
				memcpy(&cols, p + 6, 2);
				cols = BE16(cols);
				tlen = p[8];
				if (tlen > sizeof(title) - 1)
					tlen = sizeof(title) - 1;
				if (9 + tlen <= len) {
					memcpy(title, p + 9, tlen);
					title[tlen] = '\0';
					mconn_add(NULL, (pid_t)wid, -1, title);
					cwin_add_sized(wid, rows, cols);
					mconn_sync_winlist();
					if (client_mode == CLIENT_MODE_TURBO)
						turbo_sync_windows();
					need_render = 1;
					need_taskbar = 1;
				}
			}
			break;

		case IPC_MSG_PROXY_WIN_REMOVED:
			if (len >= 4) {
				uint32_t wid;

				memcpy(&wid, p, 4);
				wid = BE32(wid);
				remove_window(lp, wid);
			}
			break;

		default:
			break;
		}
		return;
	}

	/* per-window message: route to existing handlers */
	{
		struct mconn *mc = mconn_find_by_pid((pid_t)window_id);

		if (!mc)
			return;

		switch (type) {
		case IPC_MSG_OUTPUT:
			{
				struct client_window *cw;

				cw = cwin_find(window_id);
				if (!cw)
					break;
				cwin_feed_output(cw, window_id, buf, len);
				need_render = 1;
				need_taskbar = 1;
			}
			break;

		case IPC_MSG_PTY_FLAGS:
			if (len >= 1) {
				struct client_window *cw;
				uint8_t flags = (uint8_t)buf[0];

				cw = cwin_find(window_id);
				if (cw)
					predict_set_echo(cw->pred,
					    flags & IPC_PTY_ECHO);
			}
			break;

		case IPC_MSG_ROLE_CHANGE:
			if (len >= 1)
				client_role_set((uint8_t)buf[0]);
			break;

		case IPC_MSG_CLIENT_EVENT:
			share_client_event(buf, len);
			break;

		case IPC_MSG_DETACH:
			iox_loop_stop(lp);
			break;

		default:
			break;
		}
	}
}

static void
on_proxy_read(struct iox_loop *lp, int fd, unsigned events, void *arg)
{
	uint32_t window_id, type, len;
	char buf[IPC_MAX_PAYLOAD];
	int rc;

	(void)events;
	(void)arg;

	rc = proxy_msg_recv(fd, &window_id, &type, buf, sizeof(buf), &len);
	if (rc != 0) {
		iox_loop_stop(lp);	/* proxy died or pipe closed */
		return;
	}
	proxy_dispatch(lp, window_id, type, buf, len);
}

/* ---- netchan remote carrier ---- */

static void on_net_timer(struct iox_loop *lp, void *arg);
static void on_net_proxy_read(struct iox_loop *lp, int fd, unsigned events,
    void *arg);

/* CLOCK_MONOTONIC in ms, for rate-limiting roam attempts. */
static uint32_t
net_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* If the netchan client failed to send because its local address went away
 * (a network change), swap in a fresh socket and prod the proxy so its
 * netchan migrates to our new address.  Rate-limited so a genuinely-down
 * network does not spin creating sockets. */
static void
net_maybe_roam(struct iox_loop *lp)
{
	uint32_t now;
	int newfd;

	if (!rnet || !ipc_transport_netchan_roam_pending(rnet))
		return;
	now = net_now_ms();
	if (net_last_roam_ms && now - net_last_roam_ms < NET_ROAM_COOLDOWN_MS)
		return;
	net_last_roam_ms = now;

	newfd = ipc_transport_netchan_roam(rnet);
	if (newfd < 0)
		return;
	if (newfd != net_registered_fd) {
		if (net_registered_fd >= 0)
			iox_fd_remove(lp, net_registered_fd);
		iox_fd_add(lp, newfd, IOX_READ, on_net_proxy_read, NULL);
		net_registered_fd = newfd;
	}
	/* a window_id 0 control frame is dropped by the proxy, but it is real
	 * channel DATA from our new source, which is what makes the proxy's
	 * netchan validate and accept the migration (a keepalive ping alone
	 * would not). */
	proxy_msg_xsend(rnet, 0, IPC_MSG_NOP, NULL, 0);

	/* a network change often means the machine slept or moved, and the
	 * terminal may have switched appearance meanwhile: ask again so the
	 * mservers answer with the colors now in use */
	term_colors_query();
	term_cell_px_query();
}

/* service netchan, then dispatch every complete envelope now buffered.
 * a dead link stops the loop. */
static void
net_pump_and_drain(struct iox_loop *lp)
{
	char buf[IPC_MAX_PAYLOAD];
	uint32_t type, len, wid;

	if (!rnet)
		return;
	if (ipc_transport_netchan_pump(rnet) != 0) {
		iox_loop_stop(lp);
		return;
	}
	for (;;) {
		int r = ipc_transport_netchan_try_recv(rnet, &type, buf,
		    sizeof(buf), &len);

		if (r == 1)
			break;
		if (r < 0) {
			iox_loop_stop(lp);
			return;
		}
		if (proxy_msg_xdecode(&wid, buf, &len) != 0)
			continue;
		proxy_dispatch(lp, wid, type, buf, len);
	}
}

static void
net_rearm_timer(struct iox_loop *lp)
{
	int ms;

	if (!rnet)
		return;
	ms = ipc_transport_netchan_timeout(rnet);
	if (ms < 0 || ms > NET_SERVICE_MS)
		ms = NET_SERVICE_MS;
	if (net_service_timer >= 0)
		iox_timer_remove(lp, net_service_timer);
	net_service_timer = iox_timer_add(lp, ms, on_net_timer, NULL);
}

static void
on_net_timer(struct iox_loop *lp, void *arg)
{
	(void)arg;
	net_service_timer = -1;
	net_pump_and_drain(lp);
	if (!iox_loop_is_stopped(lp)) {
		net_maybe_roam(lp);
		net_rearm_timer(lp);
	}
}

static void
on_net_proxy_read(struct iox_loop *lp, int fd, unsigned events, void *arg)
{
	(void)fd;
	(void)events;
	(void)arg;
	net_pump_and_drain(lp);
}

/* parse a PROXY_READY window-list payload (count + per-window records)
 * into client windows.  shared by the SSH and netchan discovery paths. */
static void
proxy_populate_windows(const uint8_t *buf, uint32_t len)
{
	const uint8_t *p = buf;
	uint16_t count;
	int i;

	if (len < 2)
		return;
	memcpy(&count, p, 2);
	count = BE16(count);
	p += 2;
	len -= 2;

	for (i = 0; i < count; i++) {
		uint32_t wid;
		uint16_t rows, cols;
		uint8_t tlen;
		char title[128];
		size_t need;

		if (len < 9)
			break;
		memcpy(&wid, p, 4);
		wid = BE32(wid);
		memcpy(&rows, p + 4, 2);
		rows = BE16(rows);
		memcpy(&cols, p + 6, 2);
		cols = BE16(cols);
		tlen = p[8];
		need = 9 + tlen;
		if (need > len)
			break;
		if (tlen > sizeof(title) - 1)
			tlen = sizeof(title) - 1;
		memcpy(title, p + 9, tlen);
		title[tlen] = '\0';

		mconn_add(NULL, (pid_t)wid, -1, title);
		cwin_add_sized(wid, rows, cols);

		p += need;
		len -= (uint32_t)need;
	}
}

static int
mconn_discover_remote(struct iox_loop *lp)
{
	uint32_t window_id, type, len;
	uint8_t buf[4096];
	int rc;

	rc = proxy_msg_recv(rproxy_fd, &window_id, &type,
	    buf, sizeof(buf), &len);
	if (rc != 0 || type != IPC_MSG_PROXY_READY || len < 2)
		return -1;

	proxy_populate_windows(buf, len);

	/* register proxy fd for incoming messages */
	iox_fd_add(lp, rproxy_fd, IOX_READ, on_proxy_read, NULL);

	return mconn_count;
}

static int
mconn_discover_remote_net(struct iox_loop *lp)
{
	uint32_t type, len, wid;
	uint8_t buf[4096];
	int rc;

	/* the proxy sends PROXY_READY first; a blocking recv is fine here,
	 * before the event loop starts. */
	rc = ipc_transport_recv(rnet, &type, (char *)buf, sizeof(buf), &len);
	if (rc != 0)
		return -1;
	if (proxy_msg_xdecode(&wid, buf, &len) != 0 || wid != 0 ||
	    type != IPC_MSG_PROXY_READY || len < 2)
		return -1;

	proxy_populate_windows(buf, len);

	net_registered_fd = ipc_transport_get_fd(rnet);
	iox_fd_add(lp, net_registered_fd, IOX_READ, on_net_proxy_read, NULL);
	net_rearm_timer(lp);

	return mconn_count;
}

/* remove a window completely: free VT state, drop mconn, remove from
 * WM or tile manager, and update focus.  used both when mserver
 * disconnects (keep-open disabled) and when killing a dead window. */
static void
remove_window(struct iox_loop *lp, uint32_t pid)
{
	if (scrollback_mode && scrollback_win_id == pid)
		scrollback_leave();

	cwin_remove(pid);
	mconn_remove(lp, (pid_t)pid);
	mru_remove(pid);
	mconn_sync_winlist();

	if (mconn_count == 0) {
		if (client_mode == CLIENT_MODE_TURBO)
			wm_remove(wmgr, pid);
		else if (tilemgr)
			tile_set_window(tilemgr, pid, 0, NULL);
		vt = NULL;
		need_render = 0;
		need_taskbar = 0;
		iox_loop_stop(lp);
		return;
	}

	if (client_mode == CLIENT_MODE_TURBO) {
		wm_remove(wmgr, pid);
		/* tilemgr is the inactive layout in turbo mode, but
		 * cwin_remove already freed this window's vt.  drop the
		 * orphan pane now so a later toggle back to screen does
		 * not render a stale half-width leaf over a freed vt. */
		if (tilemgr) {
			if (tile_close(tilemgr, pid) < 0)
				tile_set_window(tilemgr, pid, 0, NULL);
		}
		if (watching && watched_id == pid) {
			struct client_window *cw;
			uint32_t nid = mru_recent_live();

			watched_id = nid ? nid : (uint32_t)mconns[0].pid;
			watching = 1;
			cw = cwin_find(watched_id);
			if (cw)
				vt = cw->vt;
			wm_focus(wmgr, watched_id);
		}
		need_render = 1;
		need_taskbar = 1;
		return;
	}

	/* screen mode: always through tilemgr.
	 * cwin_remove already freed the vt, so the pane's
	 * vt pointer is dangling -- must fix before render. */
	if (tile_close(tilemgr, pid) < 0) {
		/* can't close the only pane -- reassign it
		 * to another window, or clear it */
		struct client_window *cw = NULL;

		if (mconn_count > 0) {
			uint32_t nid = mru_recent_live();

			if (!nid)
				nid = (uint32_t)mconns[0].pid;
			cw = cwin_find(nid);
			if (cw) {
				tile_set_window(tilemgr,
				    pid, nid, cw->vt);
				tile_focus(tilemgr, nid);
			}
		}
		if (!cw)
			tile_set_window(tilemgr, pid, 0, NULL);
	}
	tile_each_pane(tilemgr, tiled_resize_pane_cb, NULL);
	tile_sync_focus();
	tile_need_full = 1;
	need_render = 1;
	need_taskbar = 1;
}

static void
on_mserver_read(struct iox_loop *lp, int fd, unsigned events, void *arg)
{
	struct mconn *mc;
	uint32_t type, len;
	char buf[IPC_MAX_PAYLOAD];
	int rc, batch;

	(void)events;
	(void)arg;

	mc = mconn_find_by_fd(fd);
	if (!mc)
		return;

	/* drain all immediately available messages so a burst of
	 * small IPC writes (e.g. screen replay) is processed in
	 * one pass instead of one message per event-loop iteration */
	for (batch = 0; batch < 4096; batch++) {
		rc = ipc_transport_recv(mc->t, &type, buf, sizeof(buf), &len);
		if (rc != 0) {
			uint32_t pid = (uint32_t)mc->pid;
			struct client_window *cw = cwin_find(pid);

			if (cw && cwin_should_keep_open(cw)) {
				cw->dead = 1;
				iox_fd_remove(lp, fd);
				ipc_transport_free(mc->t);	/* closes fd */
				mc->t = NULL;
				mc->fd = -1;
				if (client_mode == CLIENT_MODE_TURBO) {
					struct wm_window *win;

					win = wm_find(wmgr, pid);
					if (win)
						wm_set_flags(wmgr, pid,
						    win->flags |
						    WM_WIN_DEAD);
				}
				mconn_sync_winlist();
				need_render = 1;
				need_taskbar = 1;
				return;
			}

			remove_window(lp, pid);
			return;
		}

		switch (type) {
		case IPC_MSG_OUTPUT:
			{
				struct client_window *cw;
				uint32_t win_id = (uint32_t)mc->pid;

				cw = cwin_find(win_id);
				if (!cw)
					break;

				cwin_feed_output(cw, win_id, buf, len);
				need_render = 1;
				need_taskbar = 1;
			}
			break;

		case IPC_MSG_PTY_FLAGS:
			if (len >= 1) {
				struct client_window *cw;
				uint32_t win_id = (uint32_t)mc->pid;
				uint8_t flags = (uint8_t)buf[0];

				cw = cwin_find(win_id);
				if (cw)
					predict_set_echo(cw->pred,
					    flags & IPC_PTY_ECHO);
			}
			break;

		case IPC_MSG_ROLE_CHANGE:
			if (len >= 1)
				client_role_set((uint8_t)buf[0]);
			break;

		case IPC_MSG_CLIENT_EVENT:
			share_client_event(buf, len);
			break;

		case IPC_MSG_DETACH:
			iox_loop_stop(lp);
			return;

		default:
			break;
		}

		{
			int avail = 0;

			if (ioctl(fd, FIONREAD, &avail) < 0 ||
			    avail < IPC_HDR_SIZE)
				break;
		}
	}
}

/* ---- session switching ---- */

static void on_sessdir_watch(struct iox_loop *lp, int fd,
    unsigned events, void *arg);

void
micro_switch_session(struct iox_loop *loop, const char *name)
{
	if (session_name && strcmp(session_name, name) == 0)
		return;

	/* save current layout */
	if (client_mode == CLIENT_MODE_TURBO)
		turbo_save_layout(session_name);
	else if (tilemgr)
		screen_save_layout(session_name);

	/* tear down current connections */
	mconn_disconnect_all(loop);
	cwin_free_all();

	/* stop watching old session directory */
	if (sessdir_watch_fd >= 0) {
		iox_fd_remove(loop, sessdir_watch_fd);
		sessdir_watch_stop(sessdir_watch_fd);
		sessdir_watch_fd = -1;
	}

	/* free layout state (both may be alive after mode toggles) */
	wm_free(wmgr);
	wmgr = NULL;
	tile_free(tilemgr);
	tilemgr = NULL;

	/* switch session name.  the token and the roster entry belong to
	 * the session we are leaving, so give them up before taking the
	 * new session's. */
	if (session_name) {
		sessdir_token_release();
		sessdir_client_unregister(session_name, client_id);
	}
	free(session_name);
	session_name = strdup(name);
	client_role = IPC_ROLE_WRITE;
	/* the token was released above along with the old session, so stop
	 * saying we hold one: claiming it here would tell the new
	 * session's servers to take the keyboard off whoever has it, which
	 * is the opposite of joining, and claim a lock this process does
	 * not hold. client_claim_role() sets it again if it wins the
	 * token here. */
	client_attach_flags &= (uint8_t)~(IPC_ATTACH_F_VIEW |
	    IPC_ATTACH_F_TOKEN);
	/* joining a session is joining its conversation from here on, not
	 * from wherever the one we left had got to */
	ctl_seq_sync();
	/* join, never take over: a key that moves this client from one
	 * session to another is not a request to end anyone else's, and
	 * the picker gives no warning that it might. The keyboard is here
	 * if nobody holds it, and asked for through the share menu if
	 * somebody does. Not taking over also keeps this off the blocking
	 * path, which matters here in a way it does not at startup: this
	 * runs inside the event loop, where a wait is a frozen screen. */
	client_claim_role(0, 0);

	/* connect to new session's servers */
	mconn_discover(loop);
	mconn_sync_winlist();
	/* the new servers get the colors on connect; ask the terminal again
	 * so a theme change since startup reaches them too */
	term_colors_query();
	term_cell_px_query();

	/* if empty session, spawn a window and re-discover */
	if (mconn_count == 0) {
		micro_spawn_window(loop, session_name);
		/* brief pause for mserver to register */
		usleep(100000);
		mconn_discover(loop);
		mconn_sync_winlist();
	}

	if (mconn_count == 0)
		return;	/* still empty -- nothing we can do */

	/* set initial focus */
	watched_id = (uint32_t)mconns[0].pid;
	watching = 1;
	{
		struct client_window *cw;

		cw = cwin_find(watched_id);
		if (cw)
			vt = cw->vt;
	}

	/* reinitialize layout for active mode */
	if (client_mode == CLIENT_MODE_TURBO) {
		wmgr = wm_new(content_rows, content_cols);
		turbo_sync_windows();
		turbo_apply_layout(session_name);
		wm_focus(wmgr, watched_id);
		overlay_repaint_fn = turbo_repaint;
		turbo_need_full = 1;
	} else {
		if (screen_apply_layout(session_name) < 0) {
			tilemgr = tile_new(content_rows, content_cols);
			tile_set_window(tilemgr, 0, watched_id, vt);
			tile_focus(tilemgr, watched_id);
		}
		overlay_repaint_fn = tiled_repaint;
		tile_each_pane(tilemgr, tiled_resize_pane_cb, NULL);
		screen_fit_all_windows();
		tile_need_full = 1;
	}

	/* watch new session directory */
	sessdir_watch_fd = sessdir_watch_start(session_name);
	if (sessdir_watch_fd >= 0) {
		iox_fd_add(loop, sessdir_watch_fd, IOX_READ,
		    on_sessdir_watch, NULL);
		sessdir_watch_degraded = 0;
	} else {
		/* Without the watch, windows we spawn ourselves still appear
		 * (micro_spawn_window schedules an active rescan), but windows
		 * created or closed by OTHER attach clients will not update
		 * live. If that becomes a problem, add a periodic timer-driven
		 * mconn_refresh() fallback here (the "#2 polling" option).
		 *
		 * Passing the keyboard does get a fallback: it is driven by
		 * a message in the session directory, and a session where
		 * nobody can hand over the keyboard is worse than a slow
		 * poll. */
		share_ctl_timer_arm(loop);
		sessdir_watch_degraded = 1;
		log_warn("sessdir watch unavailable (inotify?); windows from "
		    "other clients will not appear live");
	}

	/* take a place in the new session's roster. the entry belonging to
	 * the session we left was removed above, and without this the
	 * client is in a session that cannot see it: absent from
	 * "lumi share -l", and reachable by a kick addressed to everyone
	 * but not by one addressed to it. */
	client_roster_update();

	need_render = 1;
	need_taskbar = 1;
	sync_keybinds_title();
}

static int
mconn_refresh(struct iox_loop *lp)
{
	int added, before = mconn_count, changed;

	added = mconn_discover(lp);
	/* the roster changed if a window came or went; a watch event for
	 * anything else (a layout save, a title) leaves the screen alone */
	changed = added > 0 || mconn_count != before + added;
	mconn_sync_winlist();

	/* resize newly discovered windows to screen content size
	 * (screen mode only -- turbo_sync_windows handles its own).
	 * for 1-pane tilemgr this is the full screen; for multi-pane
	 * the window will be resized when assigned to a pane. */
	if (added > 0 && client_mode != CLIENT_MODE_TURBO) {
		int i;

		for (i = 0; i < mconn_count; i++) {
			struct client_window *cw;

			cw = cwin_find((uint32_t)mconns[i].pid);
			if (!cw)
				continue;
			if (vt_buf_rows(cw->vt->buf) == content_rows &&
			    vt_buf_cols(cw->vt->buf) == content_cols)
				continue;
			vt_state_resize(cw->vt,
			    content_rows, content_cols);
			mconn_ipc_send_size(&mconns[i],
			    IPC_MSG_WIN_RESIZE,
			    content_rows, content_cols);
		}
	}

	/* keep watched_id / vt in sync for all modes */
	if (watching && !mconn_find_by_pid((pid_t)watched_id))
		watching = 0;

	if (client_mode == CLIENT_MODE_TURBO) {
		/* turbo focus: no tile panes involved */
		if (added > 0 && mconn_count > 0) {
			watched_id = (uint32_t)mconns[mconn_count - 1].pid;
			watching = 1;
			{
				struct client_window *cw;

				cw = cwin_find(watched_id);
				if (cw)
					vt = cw->vt;
			}
		} else if (!watching && mconn_count > 0) {
			watched_id = (uint32_t)mconns[0].pid;
			watching = 1;
			{
				struct client_window *cw;

				cw = cwin_find(watched_id);
				if (cw)
					vt = cw->vt;
			}
		}
		turbo_sync_windows();
		if (watching)
			wm_focus(wmgr, watched_id);
		need_render = 1;
		need_taskbar = 1;
		return added;
	}

	/* screen mode: assign new windows to empty tile panes first,
	 * then update focus. only try newly added windows so we don't
	 * assign an already-displayed window to an empty pane.
	 *
	 * Each newly added pid gets exactly one placement attempt, whether
	 * or not an earlier one in the same batch already found a pane --
	 * a previous version of this loop broke after the first success,
	 * silently dropping every other window spawned in the same refresh
	 * (e.g. two splits close enough together to both register between
	 * one discovery pass). tile_pane_geometry() skips a pid that is
	 * somehow already placed, so a window can never end up bound to
	 * two leaves at once -- the direct cause, confirmed by dumping the
	 * tree at exit, of a heap-use-after-free crash: two leaves sharing
	 * one window_id, one of them later spliced into the tree a second
	 * time as still-empty, producing a node reachable from two parents
	 * that node_free() then visited (and freed) twice. */
	{
		int any_assigned = 0;

		if (added > 0) {
			int i;

			for (i = mconn_count - added; i < mconn_count; i++) {
				uint32_t pid = (uint32_t)mconns[i].pid;
				struct client_window *cw;

				cw = cwin_find(pid);
				if (!cw)
					continue;
				if (tile_pane_geometry(tilemgr, pid,
				    NULL, NULL, NULL, NULL) == 0)
					continue;	/* already placed */

				if (tile_set_window(tilemgr, 0,
				    pid, cw->vt) == 0) {
					tile_focus(tilemgr, pid);
					any_assigned = 1;
					continue;
				}

				/* no empty pane left for this one -- swap it
				 * into the currently focused pane, like
				 * C-a c would */
				{
					uint32_t old_id =
					    tile_focused_id(tilemgr);

					if (tile_set_window(tilemgr, old_id,
					    pid, cw->vt) == 0) {
						tile_focus(tilemgr, pid);
						any_assigned = 1;
					}
				}
			}
			if (any_assigned) {
				tile_each_pane(tilemgr,
				    tiled_resize_pane_cb, NULL);
				tile_sync_focus();
			}
		}

		if (!watching && mconn_count > 0) {
			/* current focus died -- swap to first window */
			uint32_t new_id = (uint32_t)mconns[0].pid;
			struct client_window *cw;

			cw = cwin_find(new_id);
			if (cw) {
				tile_show_window(new_id, cw->vt);
				tile_sync_focus();
			}
			changed = 1;
		}
	}

	/* a full redraw only for a roster change; a window switch saves the
	 * layout, which trips the watch, and redrawing then would send the
	 * screen and the kitty images a second time */
	if (changed)
		tile_need_full = 1;
	need_render = 1;
	need_taskbar = 1;
	return added;
}

static void
on_sessdir_watch(struct iox_loop *lp, int fd, unsigned events, void *arg)
{
	int flags;

	(void)events;
	(void)arg;

	flags = sessdir_watch_read(fd);
	if (flags & SESSDIR_WATCH_CHANGED) {
		mconn_refresh(lp);
		share_ctl_poll(lp);
		share_marker_update();
		mirror_sync();
	}
}

static void
on_sigchld(struct iox_loop *lp, int signo, void *arg)
{
	int status;
	pid_t pid;

	(void)signo;
	(void)arg;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		if (WIFSIGNALED(status))
			log_warn("child %d killed by signal %d",
			    (int)pid, WTERMSIG(status));
		if (mconn_find_by_pid(pid))
			remove_window(lp, (uint32_t)pid);
	}
}

static void
on_shutdown_signal(struct iox_loop *lp, int signo, void *arg)
{
	(void)signo;
	(void)arg;

	mconn_disconnect_all(lp);
	iox_loop_stop(lp);
}

static void
on_sigwinch(struct iox_loop *loop, int signo, void *arg)
{
	struct winsize ws;

	(void)loop;
	(void)signo;
	(void)arg;

	if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) {
		update_content_size(ws.ws_row, ws.ws_col);
		term_cell_px_query();	/* a font change alters the cell size */
		render_resize(renderer, content_rows, content_cols);

		if (client_mode == CLIENT_MODE_TURBO) {
			wm_resize(wmgr, content_rows, content_cols);
			/* re-maximize windows to fill new size */
			for (int i = 0; i < wm_count(wmgr); i++) {
				struct wm_window *w;
				w = wm_window_at(wmgr, i);
				if (w && w->maximized) {
					w->x = 1;
					w->y = 1;
					w->w = content_cols - 2;
					w->h = content_rows - 2;
					turbo_sync_size(w->id);
				}
			}
			turbo_need_full = 1;
		} else {
			/* screen mode: always through tilemgr */
			tile_resize(tilemgr, content_rows, content_cols);
			tile_each_pane(tilemgr,
			    tiled_resize_pane_cb, NULL);
			tile_need_full = 1;
		}
		need_render = 1;
		need_taskbar = 1;
	}
}

/* ---- main ---- */

static void
get_terminal_size(int *rows, int *cols)
{
	struct winsize ws;

	if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) {
		*rows = ws.ws_row;
		*cols = ws.ws_col;
	} else {
		*rows = 24;
		*cols = 80;
	}
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: lumi-attach [-f window] [-m mode] [-n] [-v] [-x] [-F] "
	    "[-V] [-s name]\n");
	fprintf(stderr,
	    "  -f window   focus this window (by PID) after startup\n"
	    "  -m mode     UI mode: screen (default), turbo, minimal\n"
	    "  -v          attach read-only: watch without typing\n"
	    "  -x          share: attach alongside the other clients\n"
	    "              (default: take over, detaching them)\n"
	    "  -F          do not follow the other client's window and layout\n"
	    "  -n          connect via the session's net-proxy (netchan)\n"
	    "  -V          verify the net-proxy's host identity key (with -n)\n"
	    "  -s name     session name (default: 0)\n");
}

/*
 * Undo everything cmd_attach_main set up, in reverse order, so every exit
 * path leaves the terminal and session directory the way we found them.
 * Each step is guarded or idempotent, so this is safe after a partial
 * startup and safe to call more than once.  Pass clear_screen nonzero for
 * the home + erase a clean exit wants; an error exit passes 0 to keep its
 * message on screen.
 */
static void
attach_cleanup(int clear_screen)
{
	/* drop connections, the keyboard lock, and the roster entry */
	mconn_disconnect_all(NULL);
	if (session_name) {
		sessdir_token_release();
		sessdir_client_unregister(session_name, client_id);
	}

	/* remote carrier: netchan transport or the SSH-piped proxy */
	if (remote_netchan) {
		if (ui_loop && net_service_timer >= 0) {
			iox_timer_remove(ui_loop, net_service_timer);
			net_service_timer = -1;
		}
		if (rnet) {
			if (ui_loop && net_registered_fd >= 0)
				iox_fd_remove(ui_loop, net_registered_fd);
			net_registered_fd = -1;
			ipc_transport_free(rnet);	/* closes the UDP fd */
			rnet = NULL;
		}
	} else if (is_remote && rproxy_fd >= 0) {
		close(rproxy_fd);
		rproxy_fd = -1;
		if (rproxy_pid > 0)
			waitpid(rproxy_pid, NULL, 0);
	}

	gpm_mouse_shutdown(ui_loop);	/* no-op unless gpm was connected */
	if (ui_loop) {
		iox_loop_free(ui_loop);
		ui_loop = NULL;
	}

	/* terminal restore: only if we put it into raw/application mode.
	 * uses txl (cursor, clear) so it must run before txl_free below. */
	if (term_setup_done) {
		reset_terminal_modes();
		emit_mode(2004, 0);
		tio_flush(STDOUT_FILENO);
		set_cursor_vis(1);
		disable_mouse();
		reset_host_title();
		if (clear_screen) {
			const char *clr = txl_str(txl, TXL_CLEAR);
			char cup[24];
			int cuplen;

			cuplen = txl_cup(txl, cup, sizeof(cup), 0, 0);
			if (cuplen > 0)
				tio_write(STDOUT_FILENO, cup, (size_t)cuplen);
			if (clr)
				tio_write(STDOUT_FILENO, clr, strlen(clr));
			tio_flush(STDOUT_FILENO);
		}
		tio_restore(STDIN_FILENO);
		term_setup_done = 0;
	}

	if (sessdir_watch_fd >= 0) {
		sessdir_watch_stop(sessdir_watch_fd);
		sessdir_watch_fd = -1;
	}

	render_free(renderer);
	renderer = NULL;
	cwin_free_all();
	tile_free(tilemgr);
	tilemgr = NULL;
	wm_free(wmgr);
	wmgr = NULL;
	tui_term_free(tb);
	tb = NULL;
	txl_free(txl);
	txl = NULL;
	if (keybinds) {		/* keys_free does not accept NULL */
		keys_free(keybinds);
		keybinds = NULL;
	}
	taskbar_free(taskbar);
	taskbar = NULL;
	taskbar_free(scrollback_sb);
	scrollback_sb = NULL;
	free(session_name);
	session_name = NULL;
}

int
cmd_attach_main(int argc, char **argv)
{
	struct iox_loop *loop;
	const char *name = "0";
	const char *mode_str = NULL;
	uint32_t focus_window = 0;
	int rows, cols;
	int opt;
	int free_view = 0;
	int use_netchan = 0;
	int use_verify = 0;

	if (getenv("LUMI_SESSION")) {
		fprintf(stderr,
		    "lumi-attach: already inside session '%s'\n",
		    getenv("LUMI_SESSION"));
		return 1;
	}

	while ((opt = getopt(argc, argv, "Ff:m:nvxVs:")) != -1) {
		switch (opt) {
		case 'f':
			focus_window = (uint32_t)strtoul(optarg, NULL, 10);
			break;
		case 'm':
			mode_str = optarg;
			break;
		case 'n':
			use_netchan = 1;
			break;
		case 'v':
			/* ask every server for view-only; they would grant
			 * it anyway if someone else holds the keyboard.
			 * watching usually means watching what the other
			 * client is doing, so follow it by default. */
			client_attach_flags |= IPC_ATTACH_F_VIEW;
			client_attach_flags |= IPC_ATTACH_F_MIRROR;
			client_role = IPC_ROLE_VIEW;
			break;
		case 'x':
			share_join = 1;		/* join, do not displace */
			break;
		case 'F':
			free_view = 1;		/* do not follow */
			break;
		case 'V':
			use_verify = 1;
			break;
		case 's':
			name = optarg;
			break;
		default:
			usage();
			return 1;
		}
	}
	if (optind < argc)
		name = argv[optind];

	/* -F after -v, or on its own for a client that ends up read-only
	 * because someone else already has the keyboard */
	if (free_view)
		client_attach_flags &= (uint8_t)~IPC_ATTACH_F_MIRROR;

	if (use_verify && !use_netchan) {
		fprintf(stderr, "lumi-attach: -V requires -n\n");
		usage();
		return 1;
	}

	/* parse mode */
	if (mode_str) {
		if (strcmp(mode_str, "turbo") == 0)
			client_mode = CLIENT_MODE_TURBO;
		else if (strcmp(mode_str, "screen") == 0)
			client_mode = CLIENT_MODE_SCREEN;
		else if (strcmp(mode_str, "minimal") == 0)
			client_mode = CLIENT_MODE_MINIMAL;
		else {
			fprintf(stderr,
			    "lumi-attach: unknown mode '%s'\n",
			    mode_str);
			usage();
			return 1;
		}
	}

	dbg_init();
	rune_width_init();
	client_identity_init();
	get_terminal_size(&rows, &cols);
	update_content_size(rows, cols);

	{
		const char *ruser, *rhost, *rsess;

		if (name && strncmp(name, "lumi://", 7) == 0) {
			/* direct-connect: dial a persistently-listening
			 * net-proxy and authenticate over netchan, no ssh. */
			is_remote = 1;
			remote_netchan = 1;
			if (start_net_proxy_direct(name) < 0) {
				fprintf(stderr,
				    "lumi-attach: failed to connect to %s\n",
				    name);
				return 1;
			}
		} else if (use_netchan && parse_session_name(name, &ruser,
		    &rhost, &rsess)) {
			/* remote host: bootstrap the proxy over ssh, then
			 * dial its endpoint directly over encrypted netchan. */
			is_remote = 1;
			remote_netchan = 1;
			session_name = strdup(rsess);
			if (start_net_proxy_ssh(ruser, rhost, rsess,
			    use_verify) < 0) {
				fprintf(stderr,
				    "lumi-attach: failed to reach net-proxy "
				    "on %s\n", name);
				free(session_name);
				return 1;
			}
		} else if (use_netchan) {
			/* local host: attach to a proxy already serving the
			 * session on this machine over loopback. */
			is_remote = 1;
			remote_netchan = 1;
			session_name = strdup(name);
			if (start_net_proxy(name, use_verify) < 0) {
				fprintf(stderr,
				    "lumi-attach: failed to connect to "
				    "net-proxy for session '%s'\n", name);
				free(session_name);
				return 1;
			}
		} else if (parse_session_name(name, &ruser, &rhost, &rsess)) {
			is_remote = 1;
			session_name = strdup(rsess);
			if (start_proxy(ruser, rhost, rsess) < 0) {
				fprintf(stderr,
				    "lumi-attach: failed to start proxy "
				    "to %s\n", name);
				free(session_name);
				return 1;
			}
		} else {
			session_name = strdup(name);
		}
	}

	/* A session closed to further clients: stay out, before touching
	 * the terminal, so the refusal is a plain line of text rather than
	 * something printed into a screen we just took over. Cooperating
	 * clients honor this; it prevents joining by accident and is not a
	 * defense against a client that does not care. */
	if (!is_remote && session_name && sessdir_share_locked(session_name)) {
		fprintf(stderr, "lumi-attach: session '%s' is locked "
		    "against new clients\n", session_name);
		free(session_name);
		return 1;
	}

	{
		struct cfg *cfg;
		const char *xdg, *home;
		char cfgpath[4096];

		cfg = cfg_new();
		xdg = getenv("XDG_CONFIG_HOME");
		home = getenv("HOME");
		if (xdg && xdg[0])
			snprintf(cfgpath, sizeof(cfgpath),
			    "%s/lumi/lumi.conf", xdg);
		else if (home && home[0])
			snprintf(cfgpath, sizeof(cfgpath),
			    "%s/.config/lumi/lumi.conf", home);
		else
			cfgpath[0] = '\0';

		if (cfgpath[0])
			cfg_load(cfg, cfgpath);

		keybinds = keys_new(0x01);
		if (!keybinds) {
			log_err("failed to create key bindings");
			cfg_free(cfg);
			return 1;
		}
		keys_default(keybinds);
		keys_load_cfg(keybinds, cfg);
		keys_set_timeout_cb(keybinds, on_prefix_timeout, NULL);

		taskbar = taskbar_new();
		taskbar_load_cfg(taskbar, cfg);

		theme_load_cfg(cfg);

		/* attach.mode from config (command-line overrides) */
		if (!mode_str) {
			const char *val = cfg_get(cfg, "attach.mode");

			if (val && strcmp(val, "turbo") == 0)
				client_mode = CLIENT_MODE_TURBO;
			else if (val && strcmp(val, "minimal") == 0)
				client_mode = CLIENT_MODE_MINIMAL;
		}

		{
			const char *val;

			val = cfg_get(cfg, "attach.keep-open");
			if (val && (strcmp(val, "true") == 0 ||
			    strcmp(val, "yes") == 0 ||
			    strcmp(val, "1") == 0))
				keep_open_default = 1;

			val = cfg_get(cfg, "attach.altscreen-scrollback");
			if (val && (strcmp(val, "true") == 0 ||
			    strcmp(val, "yes") == 0 ||
			    strcmp(val, "1") == 0))
				altscreen_scrollback = 1;

			/* hold Alt to forward one mouse event to the app;
			 * off by default to leave Alt+click for selection */
			val = cfg_get(cfg, "attach.mouse-passthru-alt");
			if (val && (strcmp(val, "true") == 0 ||
			    strcmp(val, "yes") == 0 ||
			    strcmp(val, "1") == 0))
				mouse_alt_passthru = 1;

			/* whether a redraw re-places kitty images the host holds
			 * or transmits them all again */
			val = cfg_get(cfg, "attach.graphics-replay");
			if (val && strcmp(val, "full") == 0)
				gfx_replay_lazy = 0;

			/* how the presence marker reads, not whether it
			 * appears: %w writers, %v viewers, %n clients */
			val = cfg_get(cfg, "share.indicator");
			if (val && val[0])
				snprintf(share_indicator_fmt,
				    sizeof(share_indicator_fmt), "%s", val);

			val = cfg_get(cfg, "share.resize");
			if (val && strcmp(val, "negotiate") == 0)
				share_resize_negotiate = 1;
		}

		cfg_free(cfg);
	}

	/* minimal mode: no taskbar, use full terminal height */
	if (client_mode == CLIENT_MODE_MINIMAL) {
		taskbar_visible = 0;
		update_content_size(rows, cols);
	}

	txl = txl_new(NULL);
	if (!txl) {
		log_err("failed to create terminal translation");
		attach_cleanup(0);
		return 1;
	}

	if (!theme)
		theme = tui_theme_default();
	tui_stack_init(&overlay);
	tb = tui_term_new(txl, STDOUT_FILENO);
	if (!tb) {
		log_err("failed to create terminal backend");
		attach_cleanup(0);
		return 1;
	}

	renderer = render_new(content_rows, content_cols, txl);
	if (!renderer) {
		log_err("failed to create renderer");
		attach_cleanup(0);
		return 1;
	}

	if (client_mode == CLIENT_MODE_TURBO) {
		wmgr = wm_new(content_rows, content_cols);
		if (!wmgr) {
			log_err("failed to create window manager");
			attach_cleanup(0);
			return 1;
		}
		turbo_need_full = 1;
		overlay_repaint_fn = turbo_repaint;
	}

	if (tio_raw(STDIN_FILENO) < 0) {
		log_err("failed to set raw mode");
		attach_cleanup(0);
		return 1;
	}

	set_cursor_vis(0);

	if (client_mode != CLIENT_MODE_MINIMAL)
		enable_mouse();
	emit_mode(2004, 1);
	tio_flush(STDOUT_FILENO);
	/* terminal is now in raw/application mode; from here every exit
	 * must restore it, which attach_cleanup does when this is set.
	 * the color and cell-size queries are deliberately not sent yet:
	 * the terminal answers them on stdin, and only the event loop
	 * drains that.  a no-server exit never starts the loop, so asking
	 * here would leave the replies to land on the shell prompt after
	 * we are gone.  they go out below, once we are committed to
	 * attaching. */
	term_setup_done = 1;

	loop = iox_loop_new();
	ui_loop = loop;
	if (!loop) {
		attach_cleanup(0);	/* cooked mode before reporting */
		log_err("failed to create event loop");
		return 1;
	}

	iox_fd_add(loop, STDIN_FILENO, IOX_READ, on_stdin_read, NULL);

	/* on a raw Linux console the terminal reports no mouse events; get
	 * them from the gpm daemon instead. a no-op elsewhere and when built
	 * without gpm support. */
	if (client_mode != CLIENT_MODE_MINIMAL)
		gpm_mouse_init(loop, dispatch_input);

	/* messages posted before we existed are not ours to act on */
	ctl_seq_sync();

	/* decide the role before the first ATTACH goes out, so every
	 * window is asked for the same thing, and the sizing stance with
	 * it: the handshake carries both */
	client_claim_role(1, TAKEOVER_WAIT_MS);
	if (client_role != IPC_ROLE_WRITE && !share_resize_negotiate)
		client_attach_flags |= IPC_ATTACH_F_SIZE_OBSERVE;

	{
		/* discover mservers: remote via proxy, local via sessdir */
		if (is_remote && remote_netchan)
			mconn_discover_remote_net(loop);
		else if (is_remote)
			mconn_discover_remote(loop);
		else
			mconn_discover(loop);
		if (mconn_count == 0) {
			/* restore the terminal before reporting, so the
			 * message prints in cooked mode and its newline
			 * returns the carriage for the shell prompt */
			attach_cleanup(0);
			log_err("no servers in session '%s'", name);
			return 1;
		}

		/* committed to attaching: now ask the terminal for its
		 * colors and cell size.  the event loop (started below)
		 * reads the replies off stdin and forwards the colors to
		 * the mservers. */
		term_colors_query();
		term_cell_px_query();
		tio_flush(STDOUT_FILENO);

		/* set initial focus to the session's recorded foreground
		 * window; remote sessions have no local state, so fall back
		 * to the first discovered connection. */
		watched_id = is_remote ? (uint32_t)mconns[0].pid
		    : mconn_initial_focus();
		watching = 1;
		client_roster_update();	/* we are attached: say so */
		{
			struct client_window *cw;

			cw = cwin_find(watched_id);
			if (cw)
				vt = cw->vt;
		}

		if (client_mode == CLIENT_MODE_TURBO) {
			/* turbo_sync_windows adds wm windows and
			 * resizes each to its turbo tile size */
			turbo_sync_windows();
			/* override cascade with saved layout if available */
			turbo_apply_layout(name);
			wm_focus(wmgr, watched_id);
			turbo_need_full = 1;
		} else {
			/* try loading saved screen layout */
			if (screen_apply_layout(name) < 0) {
				/* no layout -- single pane with first window */
				tilemgr = tile_new(content_rows, content_cols);
				tile_set_window(tilemgr, 0, watched_id, vt);
				tile_focus(tilemgr, watched_id);
			}
			overlay_repaint_fn = tiled_repaint;

			/* resize panes to content size and tell mservers */
			tile_each_pane(tilemgr, tiled_resize_pane_cb, NULL);
			screen_fit_all_windows();
			tile_need_full = 1;
		}

		/* a restored layout may have moved focus off the initial
		 * window; sync the winlist now so the highlighted tab
		 * matches the window actually shown in the foreground. */
		{
			struct client_window *cw = cwin_find(watched_id);

			if (cw)
				vt = cw->vt;
		}
		mconn_sync_winlist();

		/* panes are now at their final size; ask each server to
		 * resync its screen so alt-screen apps are not left blank */
		mconn_request_refresh_all();

		need_render = 1;
		need_taskbar = 1;

		/* watch sessdir for new/removed mservers (local only;
		 * remote proxy handles its own watch) */
		if (!is_remote) {
			sessdir_watch_fd = sessdir_watch_start(name);
			if (sessdir_watch_fd >= 0) {
				iox_fd_add(loop, sessdir_watch_fd, IOX_READ,
				    on_sessdir_watch, NULL);
			} else {
				sessdir_watch_degraded = 1;
				log_warn("sessdir watch unavailable (inotify?); "
				    "windows from other clients will not "
				    "appear live");
				/* passing the keyboard is driven by a
				 * message in the session directory, and a
				 * session where the keyboard cannot change
				 * hands is worse than a slow poll */
				share_ctl_timer_arm(loop);
			}
		}
	}

	/* focus a specific window if requested */
	if (focus_window)
		micro_select_window(focus_window);

	/* an mserver dying must not kill us with SIGPIPE mid-write; let the
	 * write return EPIPE so we detach from that window cleanly. */
	signal(SIGPIPE, SIG_IGN);

	iox_signal_add(loop, SIGCHLD, on_sigchld, NULL);
	iox_signal_add(loop, SIGWINCH, on_sigwinch, NULL);
	iox_signal_add(loop, SIGTERM, on_shutdown_signal, NULL);
	iox_signal_add(loop, SIGINT, on_shutdown_signal, NULL);
	iox_signal_add(loop, SIGHUP, on_shutdown_signal, NULL);

	/* cursor policy: restore app-requested visibility before blocking
	 * in poll; events/rendering may move the cursor arbitrarily.
	 * prefix timeout is driven by iox_timer via sync_prefix_timer(). */
	iox_loop_start(loop);
	while (!iox_loop_is_stopped(loop)) {
		flush_render();
		set_cursor_vis(app_cursor_vis());
		tio_flush(STDOUT_FILENO);
		if (iox_loop_poll(loop) < 0)
			continue; /* EINTR */
	}

	/* save layout before teardown; only a clean exit has one worth
	 * keeping, so this stays out of attach_cleanup */
	if (client_mode == CLIENT_MODE_TURBO)
		turbo_save_layout(name);
	else if (tilemgr)
		screen_save_layout(name);

	/* clear the screen so the shell prompt starts on a fresh display */
	attach_cleanup(1);

	return 0;
}
