/* sfx.c - simple file explorer */

#include "config.h"
#include <stdio.h>
#ifdef USE_READLINE
#include <readline/history.h>
#include <readline/readline.h>
#undef ESC /* readline's chardefs.h defines ESC; we define our own below */
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>

#define ESC "\033"
#define ESC_CUP ESC "[%d;%dH" /* cursor position (1-based) */
#define ESC_EL ESC "[K"	      /* erase to end of line */
#define ESC_ED ESC "[2J"      /* erase display */
#define ESC_HOME ESC "[H"     /* cursor to top-left */
#define ESC_REV ESC "[7m"     /* reverse video */
#define ESC_NRM ESC "[m"      /* attributes off */
#define ESC_BOLD ESC "[1m"    /* bold */
#define ESC_DIM ESC "[2m"     /* dim/faint */
#define ESC_CYAN ESC "[36m"   /* cyan — symlinks */
#define ESC_GREEN ESC "[32m"  /* green — executables */
#define ESC_YEL ESC "[33m"    /* yellow — special files */
#define ESC_HIDE ESC "[?25l"  /* hide cursor */
#define ESC_SHOW ESC "[?25h"  /* show cursor */

#define BACKSPACE 0x7f

#ifndef CLIPBOARD
#ifdef __APPLE__
#define CLIPBOARD "pbcopy"
#else
#define CLIPBOARD "xclip -selection clipboard"
#endif
#endif

#ifndef SHOWHIDDEN
#define SHOWHIDDEN 1
#endif

#ifndef REFRESHMS
#define REFRESHMS 500
#endif

#define MAXENT 4096
#define MSGBUFSZ 512
#define OUTBUFSZ 8192 /* captured output of a `:` command */
#define MAXOUT 256    /* lines kept from that output */
#define MAXCOMP 256   /* candidates kept per completion cycle */
#define IDCACHE 256   /* slots in the uid/gid name caches */
#define IDNAMELEN 32  /* a cached user or group name, truncated to fit */

enum {
	KEY_UP = 256,
	KEY_DOWN,
	KEY_PGUP,
	KEY_PGDN,
	KEY_HOME,
	KEY_END,
};

#define MAXTABS 8

typedef struct tab Tab;
struct tab {
	char cwd[PATH_MAX];
	int sel;
	int top;
	char search[NAME_MAX + 1];
	int have_search;
	int search_dim;
	int marks[26];
};

typedef struct entry Entry;
struct entry {
	char name[NAME_MAX + 1];
	struct stat st;
};

/*
 * Widths of the listing columns, sized to the directory on screen so
 * that a value too wide for its field cannot push the columns after
 * it out of line.
 */
typedef struct cols Cols;
struct cols {
	int nlink;
	int user;
	int grp;
	int size;
	int time;
};

/*
 * A directory's change stamp, taken when the directory is read and
 * compared against a fresh one to detect changes made from outside
 * sfx. Second-resolution mtime is paired with the size, the link
 * count, and the inode, so that a change within the same second is
 * still seen whenever it alters any of those.
 */
typedef struct stamp Stamp;
struct stamp {
	time_t sec;
	off_t size;
	nlink_t nlink;
	ino_t ino;
};

typedef struct state State;
struct state {
	int rows, cols;
	struct termios orig;
	Entry *ents;
	int nent;
	int sel;
	int top;
	char cwd[PATH_MAX];
	char msg[MSGBUFSZ];
	int have_msg;
	char search[NAME_MAX + 1];
	int have_search;
	int search_dim; /* dim non-matching entries; cleared on cursor movement
			 */
	int marks[26];	/* jump marks; -1 = unset */
	int visual;	/* visual selection active */
	int vanchor;	/* visual selection anchor index */
	int pending_g;	/* waiting for second 'g' press */
	int split;	/* split-panel mode */
	int showdot;	/* 1 = list dot files */
	Entry *pents;	/* preview panel entries */
	int pnent;	/* preview entry count */
	char ppath[PATH_MAX]; /* path currently loaded in pents */
	Cols wid;	      /* listing column widths */
	Stamp cwdst;	      /* change stamp of cwd when last read */
	Stamp pst;	      /* change stamp of ppath when last read */
	char out[OUTBUFSZ];   /* captured output of the last `:` command */
	char *outl[MAXOUT];   /* line starts inside out */
	int nout;	      /* lines captured; 0 = no output pane */
	int outtrunc;	      /* output did not fit in out or outl */
	char outcmd[64];      /* command that produced out */
	int outst;	      /* exit status of that command */
	char yankdir[PATH_MAX]; /* directory that holds yanks */
	int nyank;	      /* entries that `p` pastes; 0 = none */
	int yankmv;	      /* `p` moves yanks instead of copying them */
};

/* prototypes */
static void rawmode(void);
static void cookmode(void);
static void sigkeys(int on);
static void reclaim_tty(void);
static void waitchild(pid_t pid, int *st);
static void query_dims(void);
static int readkey(void);
static int waitkey(int ms);
static void fmt_mode(mode_t m, char *buf);
static void fmt_size(off_t sz, char *buf, size_t bufsz);
static void fmt_time(time_t t, char *buf, size_t bufsz);
static const char *user_name(uid_t uid);
static const char *group_name(gid_t gid);
static void measure_cols(void);
static void fmt_entry(Entry *e, char *buf, size_t bufsz);
static int ent_cmp(const void *a, const void *b);
static int listed(const char *name);
static int stamp_of(const char *path, Stamp *s);
static int stamp_eq(const Stamp *a, const Stamp *b);
static int dir_stale(void);
static int load_dir(const char *path);
static int climb_to_live(void);
static int reload_dir(void);
static void autorefresh(void);
static void nav_to(const char *path);
static void cursor_at(int row, int col);
static void draw_entry(int row, int idx, Entry *e, int col_start,
		       int max_width);
static void draw_status(void);
static void clear_out(void);
static void split_out(void);
static int out_shown(void);
static void out_hint(char *buf, size_t bufsz);
static void draw_out(int row, int n);
static void load_preview(void);
static void draw_preview(int col_start, int width, int rows);
static void draw(void);
static const struct opener *match_opener(const char *name);
static void open_bg(const char *cmd, const char *path, const char *name);
static void open_fg(const char *cmd, const char *path);
static void open_entry(void);
static void spawn_shell(void);
static int run_argv_silent(char **argv);
static int needstty(const char *cmd);
static void run_tty(const char *cmd);
static void run_capture(const char *cmd);
static void rename_entry(void);
static void delete_entry(void);
static void delete_visual(void);
static void yank_set(int mv);
static void yank_copy(void);
static void yank_move(void);
static int paste_one(int idx, char *name);
static void paste_entries(void);
static void draw_prompt(const char *prompt, const char *buf);
static int comp_cmp(const void *a, const void *b);
static void comp_reset(void);
static int comp_scan(const char *dir, const char *pfx);
static int comp_start(const char *buf, int len);
static int comp_path(char *buf, int bufsz, int len);
static void read_str(const char *prompt, char *buf, int bufsz,
		     const char *prefill, int (*comp)(char *, int, int));
static void read_cmd(void);
static void read_search(void);
static void search_jump(int dir);
static void tab_save(void);
static void tab_load(int idx);
static void tab_new(const char *path);
static void tab_close(void);
static void bookmark_path(char *buf, size_t bufsz);
static void bookmark_load(void);
static void bookmark_save(void);
static void bookmark_set(int idx);
static void bookmark_jump(int idx);
static void cleanup(void);
static void handle_exit(int sig);
static void handle_sigwinch(int sig);
static char *rtrim(char *s);

static State g;
static volatile sig_atomic_t resize_pending;
static Tab tabs[MAXTABS];
static int ntabs;
static int curtab;
static char bookmarks[26][PATH_MAX];
static char yanks[MAXENT][NAME_MAX + 1]; /* names inside g.yankdir */

static void
handle_sigwinch(int sig)
{
	(void)sig;
	resize_pending = 1;
}

static void
handle_exit(int sig)
{
	(void)sig;
	cleanup();
	_exit(0);
}

static void
rawmode(void)
{
	static int saved;
	struct termios t;

	if (!saved) {
		tcgetattr(STDIN_FILENO, &g.orig);
		saved = 1;
	}
	t = g.orig;
	t.c_iflag &= ~(unsigned)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
	t.c_oflag &= ~(unsigned)OPOST;
	t.c_cflag |= CS8;
	t.c_lflag &= ~(unsigned)(ECHO | ICANON | IEXTEN | ISIG);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
}

static void
cookmode(void)
{
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &g.orig);
}

/*
 * Turn the terminal signal keys on or off without leaving raw mode, so
 * that Ctrl-C reaches a child whose output we are capturing. Ctrl-Z is
 * disabled along the way, because stopping sfx here leaves the terminal
 * in raw mode.
 */
static void
sigkeys(int on)
{
	struct termios t;

	if (tcgetattr(STDIN_FILENO, &t) < 0)
		return;
	if (on) {
		t.c_lflag |= ISIG;
		t.c_cc[VSUSP] = _POSIX_VDISABLE;
	} else {
		t.c_lflag &= ~(unsigned)ISIG;
	}
	tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

/*
 * Make our process group the foreground group of the terminal again.
 * An interactive child shell takes the terminal for job control and
 * does not hand it back, and a background process that then calls
 * tcsetattr() is stopped by SIGTTOU. tcsetpgrp() raises SIGTTOU for the
 * same reason, so the signal is ignored across the call.
 */
static void
reclaim_tty(void)
{
	void (*old)(int);

	old = signal(SIGTTOU, SIG_IGN);
	tcsetpgrp(STDIN_FILENO, getpgrp());
	signal(SIGTTOU, old);
}

/*
 * Wait for a child to finish. The window-size handler is installed
 * without SA_RESTART, so a resize while a child owns the terminal
 * interrupts waitpid(); returning then would let sfx draw and read
 * keys while the child is still running.
 */
static void
waitchild(pid_t pid, int *st)
{
	*st = 0;
	while (waitpid(pid, st, 0) < 0 && errno == EINTR)
		;
}

static void
query_dims(void)
{
	struct winsize ws;

	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
		g.rows = (int)ws.ws_row;
		g.cols = (int)ws.ws_col;
	}
	if (g.rows < 2)
		g.rows = 24;
	if (g.cols < 10)
		g.cols = 80;
}

static int
readkey(void)
{
	unsigned char buf[8];
	struct pollfd pfd;
	ssize_t n;

	do {
		n = read(STDIN_FILENO, buf, 1);
	} while (n < 0 && errno == EINTR);
	if (n <= 0)
		return -1;
	if (buf[0] != 0x1b)
		return (int)buf[0];

	pfd.fd = STDIN_FILENO;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 50) <= 0)
		return 0x1b;

	n = read(STDIN_FILENO, buf + 1, sizeof(buf) - 1);
	if (n <= 0)
		return 0x1b;

	if (buf[1] == '[' && n >= 2) {
		switch (buf[2]) {
		case 'A':
			return KEY_UP;
		case 'B':
			return KEY_DOWN;
		case 'H':
			return KEY_HOME;
		case 'F':
			return KEY_END;
		case '5':
			if (n >= 4 && buf[3] == '~')
				return KEY_PGUP;
			break;
		case '6':
			if (n >= 4 && buf[3] == '~')
				return KEY_PGDN;
			break;
		}
	}
	return 0x1b;
}

/*
 * Wait for a keystroke for at most ms milliseconds, or indefinitely
 * when ms is negative. Returns 1 when a keystroke is waiting and 0
 * otherwise. An arriving signal counts as "nothing waiting", so that
 * the caller gets a chance to act on it.
 */
static int
waitkey(int ms)
{
	struct pollfd pfd;

	pfd.fd = STDIN_FILENO;
	pfd.events = POLLIN;
	return poll(&pfd, 1, ms) > 0;
}

static void
fmt_mode(mode_t m, char *buf)
{
	char t;

	if (S_ISDIR(m))
		t = 'd';
	else if (S_ISLNK(m))
		t = 'l';
	else if (S_ISBLK(m))
		t = 'b';
	else if (S_ISCHR(m))
		t = 'c';
	else if (S_ISFIFO(m))
		t = 'p';
	else if (S_ISSOCK(m))
		t = 's';
	else
		t = '-';

	buf[0] = t;
	buf[1] = (m & S_IRUSR) ? 'r' : '-';
	buf[2] = (m & S_IWUSR) ? 'w' : '-';
	buf[3] = ((m & S_ISUID) && (m & S_IXUSR)) ? 's'
		 : (m & S_ISUID)		  ? 'S'
		 : (m & S_IXUSR)		  ? 'x'
						  : '-';
	buf[4] = (m & S_IRGRP) ? 'r' : '-';
	buf[5] = (m & S_IWGRP) ? 'w' : '-';
	buf[6] = ((m & S_ISGID) && (m & S_IXGRP)) ? 's'
		 : (m & S_ISGID)		  ? 'S'
		 : (m & S_IXGRP)		  ? 'x'
						  : '-';
	buf[7] = (m & S_IROTH) ? 'r' : '-';
	buf[8] = (m & S_IWOTH) ? 'w' : '-';
	buf[9] = ((m & S_ISVTX) && (m & S_IXOTH)) ? 't'
		 : (m & S_ISVTX)		  ? 'T'
		 : (m & S_IXOTH)		  ? 'x'
						  : '-';
	buf[10] = '\0';
}

static void
fmt_size(off_t sz, char *buf, size_t bufsz)
{
	if (sz >= (off_t)1 << 30)
		snprintf(buf, bufsz, "%.1fG", (double)sz / ((off_t)1 << 30));
	else if (sz >= (off_t)1 << 20)
		snprintf(buf, bufsz, "%.1fM", (double)sz / ((off_t)1 << 20));
	else if (sz >= (off_t)1 << 10)
		snprintf(buf, bufsz, "%.1fK", (double)sz / ((off_t)1 << 10));
	else
		snprintf(buf, bufsz, "%lld", (long long)sz);
}

static void
fmt_time(time_t t, char *buf, size_t bufsz)
{
	struct tm *tm;
	time_t now;

	now = time(NULL);
	tm = localtime(&t);
	if (!tm) {
		snprintf(buf, bufsz, "?");
		return;
	}
	if (now - t > (time_t)6 * 30 * 24 * 3600 || t > now)
		strftime(buf, bufsz, "%b %e  %Y", tm);
	else
		strftime(buf, bufsz, "%b %e %H:%M", tm);
}

/*
 * Caches of user and group names, one slot per id taken modulo the
 * slot count, a colliding id simply overwriting the slot it lands in.
 * Resolving an id costs about 100 microseconds when the system has to
 * be consulted, and sizing the columns consults every entry in the
 * directory, so the lookups are worth keeping. A failed lookup is
 * cached as the number, because a tree of files owned by absent ids is
 * exactly the case that is slow without it.
 */
static struct idname {
	unsigned long id;
	int set;
	char name[IDNAMELEN];
} ucache[IDCACHE], gcache[IDCACHE];

/*
 * The name of a user id, or the id itself when it has no name. The
 * returned string stays valid until the next call for an id landing in
 * the same slot, which is long enough for one caller to use it.
 */
static const char *
user_name(uid_t uid)
{
	struct idname *c;
	struct passwd *pw;

	c = &ucache[(unsigned long)uid % IDCACHE];
	if (c->set && c->id == (unsigned long)uid)
		return c->name;

	pw = getpwuid(uid);
	if (pw)
		snprintf(c->name, sizeof(c->name), "%s", pw->pw_name);
	else
		snprintf(c->name, sizeof(c->name), "%lu", (unsigned long)uid);
	c->id = (unsigned long)uid;
	c->set = 1;
	return c->name;
}

/* The name of a group id, cached as user_name() caches a user id. */
static const char *
group_name(gid_t gid)
{
	struct idname *c;
	struct group *gr;

	c = &gcache[(unsigned long)gid % IDCACHE];
	if (c->set && c->id == (unsigned long)gid)
		return c->name;

	gr = getgrgid(gid);
	if (gr)
		snprintf(c->name, sizeof(c->name), "%s", gr->gr_name);
	else
		snprintf(c->name, sizeof(c->name), "%lu", (unsigned long)gid);
	c->id = (unsigned long)gid;
	c->set = 1;
	return c->name;
}

/*
 * Measure the listing columns against every entry in the directory.
 * The floors are the widths a fixed-width listing used, so a directory
 * whose values all fit is laid out exactly as before and only a wider
 * value widens its column.
 */
static void
measure_cols(void)
{
	char sz[24], ts[20], num[32];
	Entry *e;
	int i, n;

	g.wid.nlink = 2;
	g.wid.user = 8;
	g.wid.grp = 8;
	g.wid.size = 5;
	g.wid.time = 12;

	for (i = 0; i < g.nent; i++) {
		e = &g.ents[i];

		n = snprintf(num, sizeof(num), "%lu",
			     (unsigned long)e->st.st_nlink);
		if (n > g.wid.nlink)
			g.wid.nlink = n;

		n = (int)strlen(user_name(e->st.st_uid));
		if (n > g.wid.user)
			g.wid.user = n;

		n = (int)strlen(group_name(e->st.st_gid));
		if (n > g.wid.grp)
			g.wid.grp = n;

		fmt_size(e->st.st_size, sz, sizeof(sz));
		n = (int)strlen(sz);
		if (n > g.wid.size)
			g.wid.size = n;

		fmt_time(e->st.st_mtime, ts, sizeof(ts));
		n = (int)strlen(ts);
		if (n > g.wid.time)
			g.wid.time = n;
	}
}

static void
fmt_entry(Entry *e, char *buf, size_t bufsz)
{
	char mode[12], sz[24], ts[20];

	fmt_mode(e->st.st_mode, mode);
	fmt_size(e->st.st_size, sz, sizeof(sz));
	fmt_time(e->st.st_mtime, ts, sizeof(ts));

	snprintf(buf, bufsz, "%s %*lu %-*s %-*s %*s %-*s %s", mode, g.wid.nlink,
		 (unsigned long)e->st.st_nlink, g.wid.user,
		 user_name(e->st.st_uid), g.wid.grp, group_name(e->st.st_gid),
		 g.wid.size, sz, g.wid.time, ts, e->name);
}

static int
ent_cmp(const void *a, const void *b)
{
	const Entry *ea = a, *eb = b;

	if (strcmp(ea->name, ".") == 0)
		return -1;
	if (strcmp(eb->name, ".") == 0)
		return 1;
	if (strcmp(ea->name, "..") == 0)
		return -1;
	if (strcmp(eb->name, "..") == 0)
		return 1;
	return strcmp(ea->name, eb->name);
}

/*
 * Whether an entry belongs in a listing.
 * Names starting with a dot are listed only while the hidden-file toggle
 * is on; the two directory entries "." and ".." are always listed.
 */
static int
listed(const char *name)
{
	if (name[0] != '.')
		return 1;
	if (name[1] == '\0')
		return 1;
	if (name[1] == '.' && name[2] == '\0')
		return 1;
	return g.showdot;
}

/*
 * Take the change stamp of the directory at path. Returns -1 when the
 * directory cannot be stat'ed, and zeroes the stamp in that case.
 */
static int
stamp_of(const char *path, Stamp *s)
{
	struct stat st;

	if (stat(path, &st) < 0) {
		memset(s, 0, sizeof(*s));
		return -1;
	}
	s->sec = st.st_mtime;
	s->size = st.st_size;
	s->nlink = st.st_nlink;
	s->ino = st.st_ino;
	return 0;
}

static int
stamp_eq(const Stamp *a, const Stamp *b)
{
	return a->sec == b->sec && a->size == b->size && a->nlink == b->nlink &&
	       a->ino == b->ino;
}

/*
 * Whether a directory shown on screen has changed since it was read:
 * the current directory always, and the previewed directory as well
 * while the split panel is up. A directory that cannot be stat'ed is
 * reported unchanged, so that a directory which has been removed does
 * not provoke a reload on every check.
 */
static int
dir_stale(void)
{
	Stamp s;

	if (stamp_of(g.cwd, &s) == 0 && !stamp_eq(&s, &g.cwdst))
		return 1;
	if (g.split && g.ppath[0] && stamp_of(g.ppath, &s) == 0 &&
	    !stamp_eq(&s, &g.pst))
		return 1;
	return 0;
}

static int
load_dir(const char *path)
{
	DIR *d;
	struct dirent *de;
	Entry *e;
	char full[PATH_MAX];
	int n;

	/* stamped before the read, so that a change made during the
	 * read is seen by the next check rather than lost */
	stamp_of(path, &g.cwdst);

	d = opendir(path);
	if (!d) {
		snprintf(g.msg, sizeof(g.msg), "%s: %s", path, strerror(errno));
		g.have_msg = 1;
		return -1;
	}

	n = 0;
	while ((de = readdir(d))) {
		if (!listed(de->d_name))
			continue;
		if (n >= MAXENT) {
			snprintf(g.msg, sizeof(g.msg),
				 "%s: over %d entries, listing truncated", path,
				 MAXENT);
			g.have_msg = 1;
			break;
		}
		e = &g.ents[n];
		strncpy(e->name, de->d_name, NAME_MAX);
		e->name[NAME_MAX] = '\0';
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		if (lstat(full, &e->st) < 0)
			memset(&e->st, 0, sizeof(e->st));
		n++;
	}
	closedir(d);

	g.nent = n;
	qsort(g.ents, g.nent, sizeof(*g.ents), ent_cmp);
	measure_cols();
	return 0;
}

/*
 * Walk the current directory up to the nearest ancestor that still
 * exists and settle there. This is the recovery for a current directory
 * that has been removed while sfx was not looking at it, which is what
 * happens when a shell spawned from sfx removes it. The status line is
 * set either way. Returns 0 once a surviving ancestor has been entered,
 * -1 if there is none.
 */
static int
climb_to_live(void)
{
	char path[PATH_MAX];
	char *slash;
	int ok = 0;

	strncpy(path, g.cwd, PATH_MAX - 1);
	path[PATH_MAX - 1] = '\0';

	/* the loop stops at "/", which has no parent to climb to */
	while ((slash = strrchr(path, '/')) != NULL && path[1] != '\0') {
		if (slash == path)
			path[1] = '\0'; /* the parent of /foo is / */
		else
			*slash = '\0';
		if (chdir(path) == 0 && load_dir(path) == 0) {
			ok = 1;
			break;
		}
	}

	if (!ok) {
		snprintf(g.msg, sizeof(g.msg),
			 "directory gone and no parent left");
		g.have_msg = 1;
		return -1;
	}

	strncpy(g.cwd, path, PATH_MAX - 1);
	g.cwd[PATH_MAX - 1] = '\0';
	g.sel = 0;
	g.top = 0;
	g.visual = 0;
	g.search_dim = 0;
	clear_out();	   /* the output belongs to the directory we left */
	g.ppath[0] = '\0'; /* invalidate preview cache */
	snprintf(g.msg, sizeof(g.msg), "directory gone, moved to %s", g.cwd);
	g.have_msg = 1;
	return 0;
}

/*
 * Reload the current directory, restoring the cursor to the same filename.
 * Falls back to the last entry if the name no longer exists. Returns 0
 * normally, and -1 when the current directory itself has gone, in which
 * case the nearest surviving ancestor is loaded instead and g.msg says so.
 */
static int
reload_dir(void)
{
	char name[NAME_MAX + 1];
	int i;

	if (g.nent > 0 && g.sel >= 0 && g.sel < g.nent) {
		strncpy(name, g.ents[g.sel].name, NAME_MAX);
		name[NAME_MAX] = '\0';
	} else {
		name[0] = '\0';
	}

	if (load_dir(g.cwd) < 0) {
		climb_to_live();
		return -1;
	}

	if (name[0]) {
		for (i = 0; i < g.nent; i++) {
			if (strcmp(g.ents[i].name, name) == 0) {
				g.sel = i;
				return 0;
			}
		}
	}
	if (g.sel >= g.nent)
		g.sel = g.nent > 0 ? g.nent - 1 : 0;
	return 0;
}

/*
 * Re-read what has changed on disk and repaint. The preview cache is
 * dropped as well, because the previewed directory may have changed
 * too. Called from the main loop while sfx sits idle.
 */
static void
autorefresh(void)
{
	reload_dir();
	g.ppath[0] = '\0';
	draw();
}

/*
 * Resolve path into buf, which holds PATH_MAX bytes. POSIX lets
 * realpath() keep exactly two leading slashes, and musl does so, but
 * here they always mean the root, so one of them is dropped. Returns
 * buf, or NULL with errno set.
 */
static char *
resolve(const char *path, char *buf)
{
	if (!realpath(path, buf))
		return NULL;
	if (buf[0] == '/' && buf[1] == '/')
		memmove(buf, buf + 1, strlen(buf));
	return buf;
}

/*
 * The text to put before "/name" to name an entry of dir. It is empty
 * for the root, so that the result is "/name" instead of "//name".
 */
static const char *
stem(const char *dir)
{
	return strcmp(dir, "/") == 0 ? "" : dir;
}

static void
nav_to(const char *path)
{
	char resolved[PATH_MAX];
	char prev[PATH_MAX];
	const char *base;
	char *r;
	int i;

	strncpy(prev, g.cwd, PATH_MAX - 1);
	prev[PATH_MAX - 1] = '\0';

	r = resolve(path, resolved);
	if (!r) {
		snprintf(g.msg, sizeof(g.msg), "%s: %s", path, strerror(errno));
		g.have_msg = 1;
		return;
	}

	/*
	 * Cleared before the directory is read, so that a message from
	 * load_dir(), such as the one for a truncated listing, survives.
	 */
	g.have_msg = 0;

	/*
	 * The working directory is changed before the read, so that a
	 * failure of either step leaves the working directory and the
	 * listing agreeing with each other.
	 */
	if (chdir(resolved) < 0) {
		snprintf(g.msg, sizeof(g.msg), "chdir: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (load_dir(resolved) < 0) {
		/* the listing is unusable, so go back to where we were */
		if (g.cwd[0] && chdir(g.cwd) == 0)
			load_dir(g.cwd);
		return;
	}

	strncpy(g.cwd, resolved, PATH_MAX - 1);
	g.cwd[PATH_MAX - 1] = '\0';
	g.sel = 0;
	g.top = 0;
	g.visual = 0;
	clear_out();	   /* the output belongs to the directory we left */
	g.ppath[0] = '\0'; /* invalidate preview cache */

	/* navigating up: position cursor on the dir we came from */
	if (prev[0] && strlen(g.cwd) < strlen(prev)) {
		base = strrchr(prev, '/');
		if (base) {
			base++;
			for (i = 0; i < g.nent; i++) {
				if (strcmp(g.ents[i].name, base) == 0) {
					g.sel = i;
					break;
				}
			}
		}
	}
}

static void
cursor_at(int row, int col)
{
	printf(ESC_CUP, row, col);
}

/*
 * Draw a single directory entry.
 * In split mode col_start > 1 or max_width < g.cols; entries are padded
 * to fill the panel rather than erasing to end-of-line.
 */
static void
draw_entry(int row, int idx, Entry *e, int col_start, int max_width)
{
	char buf[512];
	int highlighted, dim, blen, pad;
	int vlo, vhi;
	mode_t mode;

	vlo = vhi = -1;
	if (g.visual) {
		vlo = g.vanchor < g.sel ? g.vanchor : g.sel;
		vhi = g.vanchor > g.sel ? g.vanchor : g.sel;
	}
	highlighted = (idx == g.sel) || (g.visual && idx >= vlo && idx <= vhi);

	fmt_entry(e, buf, sizeof(buf));
	blen = (int)strlen(buf);
	if (blen > max_width) {
		buf[max_width] = '\0';
		blen = max_width;
	}

	cursor_at(row, col_start);

	if (highlighted) {
		fputs(ESC_REV, stdout);
	} else {
		mode = e->st.st_mode;
		dim = g.search_dim && g.search[0] && !strstr(e->name, g.search);
		if (dim)
			fputs(ESC_DIM, stdout);
		else if (S_ISDIR(mode))
			fputs(ESC_BOLD, stdout);
		else if (S_ISLNK(mode))
			fputs(ESC_CYAN, stdout);
		else if (!S_ISREG(mode))
			fputs(ESC_YEL, stdout);
		else if (mode & (S_IXUSR | S_IXGRP | S_IXOTH))
			fputs(ESC_GREEN, stdout);
		else if (e->name[0] == '.')
			fputs(ESC_DIM, stdout);
	}

	fputs(buf, stdout);

	if (max_width < g.cols) {
		/* split mode: pad to fill panel so the right panel isn't
		 * clobbered */
		pad = max_width - blen;
		while (pad-- > 0)
			putchar(' ');
		fputs(ESC_NRM, stdout);
	} else {
		fputs(ESC_EL ESC_NRM, stdout);
	}
}

static void
clear_out(void)
{
	g.nout = 0;
	g.outtrunc = 0;
	g.outcmd[0] = '\0';
}

/*
 * Split the captured output into lines. Control characters other than
 * newline become spaces, so that a command cannot move our cursor or
 * set attributes on our screen.
 */
static void
split_out(void)
{
	char *p;
	int i;

	g.nout = 0;
	p = g.out;
	for (i = 0; g.out[i]; i++) {
		if (g.out[i] == '\n') {
			g.out[i] = '\0';
			if (g.nout >= MAXOUT) {
				g.outtrunc = 1;
				return;
			}
			g.outl[g.nout++] = p;
			p = g.out + i + 1;
		} else if ((unsigned char)g.out[i] < ' ') {
			g.out[i] = ' ';
		}
	}
	if (*p != '\0') {
		if (g.nout < MAXOUT)
			g.outl[g.nout++] = p;
		else
			g.outtrunc = 1;
	}
	while (g.nout > 0 && g.outl[g.nout - 1][0] == '\0')
		g.nout--;
}

/*
 * Number of captured lines the output pane shows. The pane takes at
 * most a third of the screen, and always leaves one row for the
 * listing. Returns 0 when there is nothing to show.
 */
static int
out_shown(void)
{
	int max;

	if (g.nout <= 0)
		return 0;
	max = (g.rows - 1) / 3;
	if (max > g.rows - 3)
		max = g.rows - 3;
	if (max < 1)
		return 0;
	return g.nout < max ? g.nout : max;
}

/*
 * Build the status line shown while the output pane is up.
 */
static void
out_hint(char *buf, size_t bufsz)
{
	char more[64];
	char st[32];
	int rest;

	rest = g.nout - out_shown();
	more[0] = st[0] = '\0';
	if (rest > 0 && g.outtrunc)
		snprintf(more, sizeof(more), "+%d more, truncated — ", rest);
	else if (rest > 0)
		snprintf(more, sizeof(more), "+%d more — ", rest);
	else if (g.outtrunc)
		snprintf(more, sizeof(more), "truncated — ");
	if (g.outst != 0)
		snprintf(st, sizeof(st), " (exit %d)", g.outst);
	snprintf(buf, bufsz, ":%s%s — %sEnter to dismiss", g.outcmd, st, more);
}

/*
 * Draw the output pane: a rule on row, then the first n captured lines
 * below it.
 */
static void
draw_out(int row, int n)
{
	int i;

	cursor_at(row, 1);
	fputs(ESC_DIM, stdout);
	for (i = 0; i < g.cols; i++)
		putchar('-');
	fputs(ESC_NRM, stdout);
	for (i = 0; i < n; i++) {
		cursor_at(row + 1 + i, 1);
		printf("%.*s", g.cols, g.outl[i]);
		fputs(ESC_EL, stdout);
	}
}

static void
draw_status(void)
{
	const char *text;
	char buf[PATH_MAX + 32];
	int len;

	cursor_at(g.rows, 1);
	if (g.have_msg) {
		text = g.msg;
	} else if (g.nout > 0) {
		out_hint(buf, sizeof(buf));
		text = buf;
	} else if (ntabs > 1) {
		snprintf(buf, sizeof(buf), "[%d/%d] %d/%d - %s", curtab + 1,
			 ntabs, g.nent > 0 ? g.sel + 1 : 0, g.nent, g.cwd);
		text = buf;
	} else {
		snprintf(buf, sizeof(buf), "%d/%d - %s",
			 g.nent > 0 ? g.sel + 1 : 0, g.nent, g.cwd);
		text = buf;
	}
	len = (int)strlen(text);
	if (len > g.cols)
		text += len - g.cols;
	fputs(text, stdout);
	fputs(ESC_EL, stdout);
}

/*
 * Load the preview panel for the currently selected entry.
 * Only re-reads from disk when the selection has changed.
 */
static void
load_preview(void)
{
	Entry *e;
	DIR *d;
	struct dirent *de;
	char path[PATH_MAX], full[PATH_MAX];
	int n;

	if (g.nent == 0) {
		g.pnent = 0;
		g.ppath[0] = '\0';
		return;
	}
	e = &g.ents[g.sel];
	if (!S_ISDIR(e->st.st_mode)) {
		g.pnent = 0;
		g.ppath[0] = '\0';
		return;
	}

	snprintf(path, sizeof(path), "%s/%s", g.cwd, e->name);
	if (strcmp(path, g.ppath) == 0)
		return; /* already loaded */

	stamp_of(path, &g.pst);

	d = opendir(path);
	if (!d) {
		g.pnent = 0;
		strncpy(g.ppath, path, PATH_MAX - 1);
		g.ppath[PATH_MAX - 1] = '\0';
		return;
	}

	n = 0;
	while ((de = readdir(d)) && n < MAXENT) {
		Entry *pe;

		if (!listed(de->d_name))
			continue;
		pe = &g.pents[n];
		strncpy(pe->name, de->d_name, NAME_MAX);
		pe->name[NAME_MAX] = '\0';
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		if (lstat(full, &pe->st) < 0)
			memset(&pe->st, 0, sizeof(pe->st));
		n++;
	}
	closedir(d);

	g.pnent = n;
	qsort(g.pents, g.pnent, sizeof(*g.pents), ent_cmp);
	strncpy(g.ppath, path, PATH_MAX - 1);
	g.ppath[PATH_MAX - 1] = '\0';
}

/*
 * Draw the right panel of the split view.
 * For directories: lists entry names with type colours.
 * For files: shows mode, size, and timestamp.
 */
static void
draw_preview(int col_start, int width, int rows)
{
	Entry *e, *pe;
	char buf[NAME_MAX + 2];
	char sz[24], ts[20], modebuf[12];
	mode_t mode;
	int i, row, blen, pad;

	if (g.nent == 0) {
		for (row = 1; row <= rows; row++) {
			cursor_at(row, col_start);
			fputs(ESC_EL, stdout);
		}
		return;
	}

	e = &g.ents[g.sel];

	if (!S_ISDIR(e->st.st_mode)) {
		fmt_mode(e->st.st_mode, modebuf);
		fmt_size(e->st.st_size, sz, sizeof(sz));
		fmt_time(e->st.st_mtime, ts, sizeof(ts));
		cursor_at(1, col_start);
		printf("%-*s", width, modebuf);
		cursor_at(2, col_start);
		printf("%-*s", width, sz);
		cursor_at(3, col_start);
		printf("%-*s", width, ts);
		for (row = 4; row <= rows; row++) {
			cursor_at(row, col_start);
			fputs(ESC_EL, stdout);
		}
		return;
	}

	for (i = 0, row = 1; i < g.pnent && row <= rows; i++, row++) {
		pe = &g.pents[i];
		mode = pe->st.st_mode;

		cursor_at(row, col_start);

		if (S_ISDIR(mode))
			fputs(ESC_BOLD, stdout);
		else if (S_ISLNK(mode))
			fputs(ESC_CYAN, stdout);
		else if (!S_ISREG(mode))
			fputs(ESC_YEL, stdout);
		else if (mode & (S_IXUSR | S_IXGRP | S_IXOTH))
			fputs(ESC_GREEN, stdout);
		else if (pe->name[0] == '.')
			fputs(ESC_DIM, stdout);

		strncpy(buf, pe->name, NAME_MAX);
		buf[NAME_MAX] = '\0';
		blen = (int)strlen(buf);
		if (blen > width) {
			buf[width] = '\0';
			blen = width;
		}
		fputs(buf, stdout);
		pad = width - blen;
		while (pad-- > 0)
			putchar(' ');
		fputs(ESC_NRM, stdout);
	}
	for (; row <= rows; row++) {
		cursor_at(row, col_start);
		fputs(ESC_EL, stdout);
	}
}

static void
draw(void)
{
	int i, row, visible, lwidth, sep, rstart, rwidth;
	int outn;

	outn = out_shown();
	visible = g.rows - 1 - (outn > 0 ? outn + 1 : 0);
	if (visible < 1)
		visible = 1;

	if (g.sel < g.top)
		g.top = g.sel;
	if (g.sel >= g.top + visible)
		g.top = g.sel - visible + 1;
	if (g.top < 0)
		g.top = 0;

	if (g.split && g.cols >= 20) {
		lwidth = g.cols / 2 - 1;
		sep = lwidth + 1;
		rstart = lwidth + 2;
		rwidth = g.cols - rstart + 1;
		load_preview();
	} else {
		lwidth = g.cols;
		sep = rstart = rwidth = 0;
	}

	fputs(ESC_HIDE, stdout);

	for (i = g.top, row = 1; i < g.nent && row <= visible; i++, row++) {
		draw_entry(row, i, &g.ents[i], 1, lwidth);
		if (sep) {
			cursor_at(row, sep);
			putchar('|');
		}
	}
	for (; row <= visible; row++) {
		cursor_at(row, 1);
		fputs(ESC_EL, stdout);
		if (sep) {
			cursor_at(row, sep);
			putchar('|');
		}
	}

	if (rstart)
		draw_preview(rstart, rwidth, visible);

	if (outn > 0)
		draw_out(visible + 1, outn);

	draw_status();
	fflush(stdout);
	fputs(ESC_SHOW, stdout);
	fflush(stdout);
}

/*
 * Find the opener for a filename by scanning the openers[] table.
 * Returns the first entry whose extension matches, or the default
 * (ext == NULL) entry.
 */
static const struct opener *
match_opener(const char *name)
{
	const struct opener *o;
	size_t nlen, elen;

	nlen = strlen(name);
	for (o = openers; o->ext; o++) {
		elen = strlen(o->ext);
		if (nlen >= elen && strcmp(name + nlen - elen, o->ext) == 0)
			return o;
	}
	return o; /* default entry (ext == NULL) */
}

/*
 * Launch a background (GUI) opener: fork, detach, exec.
 */
static void
open_bg(const char *cmd, const char *path, const char *name)
{
	char *args[3];
	pid_t pid;
	int fd;

	pid = fork();
	if (pid < 0) {
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (pid == 0) {
		fd = open("/dev/null", O_WRONLY);
		if (fd >= 0) {
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
			close(fd);
		}
		setsid();
		args[0] = (char *)cmd;
		args[1] = (char *)path;
		args[2] = NULL;
		execvp(cmd, args);
		_exit(127);
	}
	snprintf(g.msg, sizeof(g.msg), "%s %s", cmd, name);
	g.have_msg = 1;
}

/*
 * Launch a foreground (terminal) opener: swap to cooked mode, exec,
 * wait, restore raw mode.
 */
static void
open_fg(const char *cmd, const char *path)
{
	char *args[3];
	pid_t pid;
	int st;

	cookmode();
	fputs(ESC_NRM ESC_ED ESC_HOME, stdout);
	fflush(stdout);

	signal(SIGINT, SIG_IGN);
	pid = fork();
	if (pid < 0) {
		rawmode();
		signal(SIGINT, handle_exit);
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (pid == 0) {
		signal(SIGINT, SIG_DFL);
		args[0] = (char *)cmd;
		args[1] = (char *)path;
		args[2] = NULL;
		execvp(cmd, args);
		_exit(127);
	}
	waitchild(pid, &st);
	signal(SIGINT, handle_exit);
	reclaim_tty();
	rawmode();
	query_dims();
	g.have_msg = 0;

	/* execvp failed in the child; report it instead of failing silently */
	if (WIFEXITED(st) && WEXITSTATUS(st) == 127) {
		snprintf(g.msg, sizeof(g.msg), "%s: command not found", cmd);
		g.have_msg = 1;
	}
}

static void
open_entry(void)
{
	Entry *e;
	char path[PATH_MAX];
	const struct opener *o;
	struct stat follow;
	mode_t mode;

	if (g.nent == 0)
		return;
	e = &g.ents[g.sel];
	mode = e->st.st_mode;

	snprintf(path, sizeof(path), "%s/%s", stem(g.cwd), e->name);

	/* follow symlinks to determine target type */
	if (S_ISLNK(mode) && stat(path, &follow) == 0)
		mode = follow.st_mode;

	if (S_ISDIR(mode)) {
		nav_to(path);
		return;
	}

	if (!S_ISREG(mode))
		return;

	o = match_opener(e->name);
	if (o->bg)
		open_bg(o->cmd, path, e->name);
	else
		open_fg(o->cmd, path);
}

static void
spawn_shell(void)
{
	char *args[2];
	pid_t pid;
	int st;

	cookmode();
	fputs(ESC_NRM ESC_ED ESC_HOME, stdout);
	fflush(stdout);

	signal(SIGINT, SIG_IGN);
	pid = fork();
	if (pid < 0) {
		rawmode();
		signal(SIGINT, handle_exit);
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (pid == 0) {
		signal(SIGINT, SIG_DFL);
		setenv("SFX", "1", 1);
		args[0] = SHELL;
		args[1] = NULL;
		execvp(SHELL, args);
		_exit(127);
	}
	waitchild(pid, &st);
	signal(SIGINT, handle_exit);
	reclaim_tty();
	rawmode();
	query_dims();
	if (reload_dir() == 0)
		g.have_msg = 0;
}

/*
 * Fork and exec argv without a shell, redirecting stdout/stderr to /dev/null.
 * Returns 0 on success, -1 on fork failure or non-zero exit.
 */
static int
run_argv_silent(char **argv)
{
	pid_t pid;
	int st, fd;

	pid = fork();
	if (pid < 0) {
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return -1;
	}
	if (pid == 0) {
		fd = open("/dev/null", O_WRONLY);
		if (fd >= 0) {
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
			close(fd);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	waitchild(pid, &st);
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

/*
 * Report whether cmd names a program that needs the terminal. Only the
 * first word is examined, and its directory part is ignored.
 */
static int
needstty(const char *cmd)
{
	const char **p;
	const char *base;
	size_t i, n;

	while (*cmd == ' ')
		cmd++;
	base = cmd;
	for (i = 0; cmd[i] && cmd[i] != ' '; i++) {
		if (cmd[i] == '/')
			base = cmd + i + 1;
	}
	n = (size_t)(cmd + i - base);
	if (n == 0)
		return 0;
	for (p = ttycmds; *p; p++) {
		if (strlen(*p) == n && strncmp(base, *p, n) == 0)
			return 1;
	}
	return 0;
}

/*
 * Run cmd through the shell with the terminal handed over: leave raw
 * mode, clear the screen, wait for the command, then take the terminal
 * back. This is the path for programs that draw their own screen.
 */
static void
run_tty(const char *cmd)
{
	char *args[5];
	pid_t pid;
	int st;

	clear_out();
	cookmode();
	fputs(ESC_NRM ESC_ED ESC_HOME, stdout);
	fflush(stdout);

	signal(SIGINT, SIG_IGN);
	pid = fork();
	if (pid < 0) {
		rawmode();
		signal(SIGINT, handle_exit);
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (pid == 0) {
		signal(SIGINT, SIG_DFL);
		args[0] = SHELL;
		args[1] =
		    "-i"; /* interactive: sources rc file, expands aliases */
		args[2] = "-c";
		args[3] = (char *)cmd;
		args[4] = NULL;
		execvp(SHELL, args);
		_exit(127);
	}
	waitchild(pid, &st);
	signal(SIGINT, handle_exit);
	reclaim_tty();
	rawmode();
	query_dims();
	if (reload_dir() == 0)
		g.have_msg = 0;
}

/*
 * Run cmd through the shell with its output captured into the output
 * pane. sfx stays in raw mode and the screen is not cleared, so the
 * listing stays on screen while the command runs. Standard input is
 * /dev/null, because the command must not consume our keystrokes.
 */
static void
run_capture(const char *cmd)
{
	char *args[5];
	pid_t pid;
	int st, fd, pfd[2];
	ssize_t n;
	size_t len;

	if (pipe(pfd) < 0) {
		snprintf(g.msg, sizeof(g.msg), "pipe: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}

	clear_out();
	snprintf(g.outcmd, sizeof(g.outcmd), "%s", cmd);
	snprintf(g.msg, sizeof(g.msg), ":%s — running", g.outcmd);
	g.have_msg = 1;
	draw_status();
	fflush(stdout);

	sigkeys(1); /* so Ctrl-C interrupts the command, not sfx */
	signal(SIGINT, SIG_IGN);
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		signal(SIGINT, handle_exit);
		sigkeys(0);
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (pid == 0) {
		signal(SIGINT, SIG_DFL);
		close(pfd[0]);
		fd = open("/dev/null", O_RDONLY);
		if (fd >= 0) {
			dup2(fd, STDIN_FILENO);
			close(fd);
		}
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		args[0] = SHELL;
		args[1] =
		    "-i"; /* interactive: sources rc file, expands aliases */
		args[2] = "-c";
		args[3] = (char *)cmd;
		args[4] = NULL;
		execvp(SHELL, args);
		_exit(127);
	}

	close(pfd[1]);
	len = 0;
	while (len < sizeof(g.out) - 1) {
		n = read(pfd[0], g.out + len, sizeof(g.out) - 1 - len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		len += (size_t)n;
	}
	if (len >= sizeof(g.out) - 1)
		g.outtrunc = 1; /* the rest of the output is dropped */
	close(pfd[0]);
	waitchild(pid, &st);
	signal(SIGINT, handle_exit);
	reclaim_tty(); /* before sigkeys(): tcsetattr() from a background
			* process group is what stops us */
	sigkeys(0);

	g.out[len] = '\0';
	g.outst = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	split_out();
	if (reload_dir() < 0)
		return; /* the lost directory is the news, not the command */
	g.have_msg = 0;

	/* no output to show: report the command on the status line instead */
	if (g.nout == 0) {
		snprintf(g.msg, sizeof(g.msg), ":%s — exit %d", g.outcmd,
			 g.outst);
		g.have_msg = 1;
		clear_out();
	}
}

/*
 * Prompt for a new name and rename the selected entry in-place.
 * The prompt is pre-filled with the current filename.
 */
static void
rename_entry(void)
{
	Entry *e;
	char newname[NAME_MAX + 1];
	char oldpath[PATH_MAX], newpath[PATH_MAX];
	int i;

	if (g.nent == 0)
		return;
	e = &g.ents[g.sel];
	if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
		return;

	read_str("rename: ", newname, sizeof(newname), e->name, NULL);
	if (newname[0] == '\0' || strcmp(newname, e->name) == 0)
		return;

	snprintf(oldpath, sizeof(oldpath), "%s/%s", g.cwd, e->name);
	snprintf(newpath, sizeof(newpath), "%s/%s", g.cwd, newname);

	if (rename(oldpath, newpath) < 0) {
		snprintf(g.msg, sizeof(g.msg), "rename: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}

	load_dir(g.cwd);
	g.have_msg = 0;
	g.ppath[0] = '\0';
	for (i = 0; i < g.nent; i++) {
		if (strcmp(g.ents[i].name, newname) == 0) {
			g.sel = i;
			return;
		}
	}
	if (g.sel >= g.nent)
		g.sel = g.nent > 0 ? g.nent - 1 : 0;
}

/* Confirm and delete the selected entry using rm -rf. */
static void
delete_entry(void)
{
	Entry *e;
	char path[PATH_MAX];
	char prompt[NAME_MAX + 32];
	char *argv[4];
	int c;

	if (g.nent == 0)
		return;
	e = &g.ents[g.sel];
	if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
		return;

	snprintf(prompt, sizeof(prompt), "delete '%s'? [y/N] ", e->name);
	cursor_at(g.rows, 1);
	fputs(ESC_NRM ESC_EL, stdout);
	fputs(prompt, stdout);
	fflush(stdout);

	c = readkey();
	if (c != 'y' && c != 'Y') {
		g.have_msg = 0;
		return;
	}

	snprintf(path, sizeof(path), "%s/%s", g.cwd, e->name);
	argv[0] = "rm";
	argv[1] = "-rf";
	argv[2] = path;
	argv[3] = NULL;

	if (run_argv_silent(argv) < 0) {
		snprintf(g.msg, sizeof(g.msg), "delete failed: %s",
			 strerror(errno));
		g.have_msg = 1;
	} else {
		g.ppath[0] = '\0';
		reload_dir();
		g.have_msg = 0;
	}
}

/* Confirm and delete all entries in the visual selection. */
static void
delete_visual(void)
{
	char path[PATH_MAX];
	char prompt[64];
	char *argv[4];
	int lo, hi, n, i, c, failed;

	lo = g.vanchor < g.sel ? g.vanchor : g.sel;
	hi = g.vanchor > g.sel ? g.vanchor : g.sel;

	/* skip . and .. */
	while (lo <= hi && (strcmp(g.ents[lo].name, ".") == 0 ||
			    strcmp(g.ents[lo].name, "..") == 0))
		lo++;
	while (hi >= lo && (strcmp(g.ents[hi].name, ".") == 0 ||
			    strcmp(g.ents[hi].name, "..") == 0))
		hi--;
	if (lo > hi)
		return;

	n = hi - lo + 1;
	snprintf(prompt, sizeof(prompt), "delete %d entries? [y/N] ", n);
	cursor_at(g.rows, 1);
	fputs(ESC_NRM ESC_EL, stdout);
	fputs(prompt, stdout);
	fflush(stdout);

	c = readkey();
	if (c != 'y' && c != 'Y') {
		g.have_msg = 0;
		return;
	}

	argv[0] = "rm";
	argv[1] = "-rf";
	argv[2] = path;
	argv[3] = NULL;

	failed = 0;
	for (i = lo; i <= hi; i++) {
		snprintf(path, sizeof(path), "%s/%s", g.cwd, g.ents[i].name);
		if (run_argv_silent(argv) < 0)
			failed++;
	}

	g.ppath[0] = '\0';
	reload_dir();
	if (failed) {
		snprintf(g.msg, sizeof(g.msg), "%d deletion(s) failed", failed);
		g.have_msg = 1;
	} else {
		g.have_msg = 0;
	}
}

/*
 * Remember the selected entries for paste_entries(): the visual
 * selection when one is active, otherwise the entry under the cursor.
 * The entries . and .. are left out. mv tells a move from a copy.
 */
static void
yank_set(int mv)
{
	const char *name;
	int lo, hi, i;

	lo = hi = g.sel;
	if (g.visual) {
		lo = g.vanchor < g.sel ? g.vanchor : g.sel;
		hi = g.vanchor > g.sel ? g.vanchor : g.sel;
	}
	snprintf(g.yankdir, sizeof(g.yankdir), "%s", g.cwd);
	g.yankmv = mv;
	g.nyank = 0;
	for (i = lo; i <= hi && i < g.nent; i++) {
		name = g.ents[i].name;
		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
			continue;
		snprintf(yanks[g.nyank++], sizeof(yanks[0]), "%s", name);
	}
}

/*
 * Remember the selected entries for a copy, and pipe their full paths
 * to CLIPBOARD, one per line. When only . or .. is selected, the path
 * under the cursor still goes to the clipboard.
 * The paths are passed via stdin to avoid shell quoting issues.
 */
static void
yank_copy(void)
{
	char path[PATH_MAX];
	char *args[4];
	FILE *f;
	pid_t pid;
	int pipefd[2], st, i;

	if (g.nent == 0)
		return;

	/* stored first, so that paste works without a clipboard command */
	yank_set(0);
	snprintf(path, sizeof(path), "%s/%s", stem(g.cwd),
		 g.nyank > 0 ? yanks[0] : g.ents[g.sel].name);

	if (pipe(pipefd) < 0) {
		snprintf(g.msg, sizeof(g.msg), "pipe: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		snprintf(g.msg, sizeof(g.msg), "fork: %s", strerror(errno));
		g.have_msg = 1;
		return;
	}
	if (pid == 0) {
		close(pipefd[1]);
		dup2(pipefd[0], STDIN_FILENO);
		close(pipefd[0]);
		args[0] = SHELL;
		args[1] = "-c";
		args[2] = CLIPBOARD;
		args[3] = NULL;
		execvp(SHELL, args);
		_exit(127);
	}
	close(pipefd[0]);
	f = fdopen(pipefd[1], "w");
	if (f) {
		fputs(path, f);
		for (i = 1; i < g.nyank; i++)
			fprintf(f, "\n%s/%s", stem(g.yankdir), yanks[i]);
		fclose(f);
	} else {
		close(pipefd[1]);
	}
	waitchild(pid, &st);

	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
		snprintf(g.msg, sizeof(g.msg),
			 "clipboard failed — check CLIPBOARD in config.h");
	else if (g.nyank > 1)
		snprintf(g.msg, sizeof(g.msg), "yanked: %d entries", g.nyank);
	else
		snprintf(g.msg, sizeof(g.msg), "yanked: %s", path);
	g.have_msg = 1;
}

/*
 * Remember the selected entries, so that paste_entries() moves them.
 * Nothing changes on disk until then.
 */
static void
yank_move(void)
{
	if (g.nent == 0)
		return;
	yank_set(1);
	if (g.nyank == 0)
		snprintf(g.msg, sizeof(g.msg), "cannot move '%s'",
			 g.ents[g.sel].name);
	else if (g.nyank == 1)
		snprintf(g.msg, sizeof(g.msg), "to move: %s/%s",
			 stem(g.yankdir), yanks[0]);
	else
		snprintf(g.msg, sizeof(g.msg), "to move: %d entries", g.nyank);
	g.have_msg = 1;
}

/*
 * Copy or move yanks[idx] into the current directory. The prompt appears
 * only when the name is taken, and it repeats until the name is free, so
 * that nothing is overwritten. The name used is left in name, which
 * holds NAME_MAX + 1 bytes. Returns 0 on success, 1 when the prompt is
 * cancelled, and -1 on failure, with the reason in g.msg.
 */
static int
paste_one(int idx, char *name)
{
	char buf[NAME_MAX + 1];
	char src[PATH_MAX], dst[PATH_MAX], real[PATH_MAX];
	char *argv[5];
	struct stat st;
	size_t len;
	int n, r;

	r = snprintf(src, sizeof(src), "%s/%s", g.yankdir, yanks[idx]);
	if (r < 0 || (size_t)r >= sizeof(src)) {
		snprintf(g.msg, sizeof(g.msg), "paste: path too long");
		return -1;
	}
	if (lstat(src, &st) < 0) {
		snprintf(g.msg, sizeof(g.msg), "paste: %s: %s",
			 strerror(errno), yanks[idx]);
		return -1;
	}

	/* checked here because cp may leave a partial copy behind */
	if (S_ISDIR(st.st_mode)) {
		if (!resolve(src, real)) {
			snprintf(g.msg, sizeof(g.msg), "paste: %s",
				 strerror(errno));
			return -1;
		}
		len = strlen(real);
		if (strncmp(g.cwd, real, len) == 0 &&
		    (g.cwd[len] == '/' || g.cwd[len] == '\0')) {
			snprintf(g.msg, sizeof(g.msg),
				 "paste: a directory cannot go into itself");
			return -1;
		}
	}

	snprintf(name, NAME_MAX + 1, "%s", yanks[idx]);
	for (;;) {
		r = snprintf(dst, sizeof(dst), "%s/%s", g.cwd, name);
		if (r < 0 || (size_t)r >= sizeof(dst)) {
			snprintf(g.msg, sizeof(g.msg), "paste: path too long");
			return -1;
		}
		if (lstat(dst, &st) < 0)
			break;
		read_str("paste as: ", buf, sizeof(buf), name, NULL);
		if (buf[0] == '\0')
			return 1;
		if (strchr(buf, '/')) {
			snprintf(g.msg, sizeof(g.msg),
				 "paste: a name cannot contain '/'");
			return -1;
		}
		snprintf(name, NAME_MAX + 1, "%s", buf);
	}
	if (errno != ENOENT) {
		snprintf(g.msg, sizeof(g.msg), "paste: %s", strerror(errno));
		return -1;
	}

	snprintf(g.msg, sizeof(g.msg), "%s %s",
		 g.yankmv ? "moving" : "copying", name);
	g.have_msg = 1;
	draw_status();
	fflush(stdout);

	n = 0;
	if (g.yankmv) {
		argv[n++] = "mv"; /* also works across filesystems */
	} else {
		argv[n++] = "cp";
		argv[n++] = "-RPp"; /* keep symlinks, modes and times */
	}
	argv[n++] = src;
	argv[n++] = dst;
	argv[n] = NULL;
	if (run_argv_silent(argv) < 0) {
		snprintf(g.msg, sizeof(g.msg),
			 "paste failed, copy may be incomplete: %s", name);
		return -1;
	}
	return 0;
}

/*
 * Paste every remembered entry into the current directory. A failure
 * does not stop the others, but a cancelled prompt does. Entries that
 * have moved are forgotten, since their old paths are gone; the rest
 * stay remembered, so that another paste can retry them.
 */
static void
paste_entries(void)
{
	char name[NAME_MAX + 1], last[NAME_MAX + 1];
	char err[MSGBUFSZ];
	const char *verb;
	int i, r, total, keep, done, failed;

	total = g.nyank;
	if (total == 0) {
		snprintf(g.msg, sizeof(g.msg), "nothing to paste");
		g.have_msg = 1;
		return;
	}
	verb = g.yankmv ? "moved" : "pasted";
	last[0] = err[0] = '\0';
	keep = done = failed = r = 0;
	for (i = 0; i < total; i++) {
		if (r != 1)
			r = paste_one(i, name);
		if (r == 0) {
			done++;
			snprintf(last, sizeof(last), "%s", name);
			if (g.yankmv)
				continue;
		} else if (r < 0) {
			failed++;
			snprintf(err, sizeof(err), "%s", g.msg);
		}
		if (keep != i)
			memcpy(yanks[keep], yanks[i], sizeof(yanks[0]));
		keep++;
	}
	g.nyank = keep;

	g.ppath[0] = '\0';
	if (reload_dir() < 0)
		return; /* the lost directory is the news, not the paste */
	for (i = 0; last[0] && i < g.nent; i++) {
		if (strcmp(g.ents[i].name, last) == 0) {
			g.sel = i;
			break;
		}
	}

	g.have_msg = 1;
	if (failed > 0 && total == 1)
		snprintf(g.msg, sizeof(g.msg), "%s", err);
	else if (failed > 0)
		/* counts last: a long status line loses its start */
		snprintf(g.msg, sizeof(g.msg), "%s — %s %d of %d, %d failed",
			 err, verb, done, total, failed);
	else if (total == 1 && done == 1)
		snprintf(g.msg, sizeof(g.msg), "%s: %s", verb, last);
	else if (total == 1)
		g.have_msg = 0; /* cancelled */
	else if (done < total)
		snprintf(g.msg, sizeof(g.msg), "%s %d of %d, cancelled", verb,
			 done, total);
	else
		snprintf(g.msg, sizeof(g.msg), "%s: %d entries", verb, done);
}

/* Repaint the prompt line with the current input buffer. */
static void
draw_prompt(const char *prompt, const char *buf)
{
	cursor_at(g.rows, 1);
	fputs(ESC_NRM ESC_EL, stdout);
	fputs(prompt, stdout);
	fputs(buf, stdout);
	fflush(stdout);
}

/*
 * Tab-completion state for the `:` prompt. ncomp is non-zero while a
 * cycle is active: each further Tab swaps in the next candidate. Any
 * other key calls comp_reset(), so the next Tab starts a fresh cycle.
 */
static char comps[MAXCOMP][NAME_MAX + 2]; /* room for a trailing '/' */
static int ncomp;			  /* candidates found */
static int icomp;			  /* candidate currently inserted */
static int compbase;			  /* offset in buf of that candidate */

static int
comp_cmp(const void *a, const void *b)
{
	return strcmp((const char *)a, (const char *)b);
}

static void
comp_reset(void)
{
	ncomp = 0;
	icomp = 0;
	compbase = 0;
}

/*
 * Fill comps[] with the names in dir that start with pfx, sorted, each
 * directory carrying a trailing '/'. Returns the number of candidates.
 * Hidden names are offered only when pfx itself starts with a dot.
 */
static int
comp_scan(const char *dir, const char *pfx)
{
	DIR *d;
	struct dirent *de;
	struct stat st;
	char path[PATH_MAX];
	size_t plen, k;
	int n;

	d = opendir(dir);
	if (!d)
		return 0;

	plen = strlen(pfx);
	n = 0;
	while ((de = readdir(d)) != NULL && n < MAXCOMP) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		if (plen == 0 && de->d_name[0] == '.')
			continue;
		if (strncmp(de->d_name, pfx, plen) != 0)
			continue;
		snprintf(comps[n], sizeof(comps[n]), "%s", de->d_name);
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		k = strlen(comps[n]);
		if (stat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
		    k + 1 < sizeof(comps[n])) {
			comps[n][k] = '/';
			comps[n][k + 1] = '\0';
		}
		n++;
	}
	closedir(d);
	qsort(comps, (size_t)n, sizeof(comps[0]), comp_cmp);
	return n;
}

/*
 * Start a completion cycle for the token at the end of buf. The token
 * runs from after the last space to the end; the part after its last
 * '/' is the prefix to match, and the part before it names the
 * directory to scan. Returns -1 when nothing matches.
 */
static int
comp_start(const char *buf, int len)
{
	char dir[PATH_MAX];
	char pfx[NAME_MAX + 1];
	int tok, slash, i;
	size_t n;

	tok = 0;
	slash = -1;
	for (i = 0; i < len; i++) {
		if (buf[i] == ' ')
			tok = i + 1;
		else if (buf[i] == '/')
			slash = i;
	}
	if (slash < tok)
		slash = -1; /* that '/' belongs to an earlier token */

	if (slash >= 0) {
		n = (size_t)(slash - tok) + 1; /* keep the '/' itself */
		if (n >= sizeof(dir))
			return -1;
		memcpy(dir, buf + tok, n);
		dir[n] = '\0';
		compbase = slash + 1;
	} else {
		snprintf(dir, sizeof(dir), ".");
		compbase = tok;
	}

	if (dir[0] == '~' && (dir[1] == '/' || dir[1] == '\0')) {
		char tmp[PATH_MAX];
		const char *home;

		home = getenv("HOME");
		if (home) {
			snprintf(tmp, sizeof(tmp), "%s%s", home, dir + 1);
			snprintf(dir, sizeof(dir), "%s", tmp);
		}
	}

	n = (size_t)(len - compbase);
	if (n >= sizeof(pfx))
		return -1;
	memcpy(pfx, buf + compbase, n);
	pfx[n] = '\0';

	ncomp = comp_scan(dir, pfx);
	if (ncomp == 0)
		return -1;
	icomp = 0;
	return 0;
}

/*
 * Complete the path being typed at the end of buf. The first Tab
 * inserts the first candidate; each further Tab replaces it with the
 * next one and wraps around. Returns the new length of buf.
 */
static int
comp_path(char *buf, int bufsz, int len)
{
	size_t n;

	if (ncomp > 0) {
		icomp = (icomp + 1) % ncomp;
	} else if (comp_start(buf, len) < 0) {
		putchar('\a');
		return len;
	}

	n = strlen(comps[icomp]);
	if (compbase + (int)n >= bufsz) {
		comp_reset();
		return len;
	}
	memcpy(buf + compbase, comps[icomp], n + 1);
	len = compbase + (int)n;

	/* a lone directory: let the next Tab list what is inside it */
	if (ncomp == 1)
		comp_reset();
	return len;
}

#ifdef USE_READLINE
static const char *rl_prefill_str;
static int
rl_prefill_hook(void)
{
	if (rl_prefill_str && rl_prefill_str[0])
		rl_insert_text(rl_prefill_str);
	rl_prefill_str = NULL;
	return 0;
}
#endif

/*
 * Read a string from the user into buf (at most bufsz-1 chars).
 * Shows prompt at the status bar. If prefill is non-NULL the input
 * is pre-populated with that string (useful for rename). If comp is
 * non-NULL, Tab calls it to complete the input in place.
 * Sets buf[0] = '\0' if the user aborts with Escape.
 */
static void
read_str(const char *prompt, char *buf, int bufsz, const char *prefill,
	 int (*comp)(char *, int, int))
{
#ifdef USE_READLINE
	char *line;

	(void)comp; /* readline does its own completion */
	cookmode();
	cursor_at(g.rows, 1);
	fputs(ESC_NRM ESC_EL, stdout);
	fflush(stdout);
	rl_prefill_str = prefill;
	rl_startup_hook = rl_prefill_hook;
	line = readline(prompt);
	rawmode();
	if (line == NULL) {
		buf[0] = '\0';
		return;
	}
	strncpy(buf, line, bufsz - 1);
	buf[bufsz - 1] = '\0';
	free(line);
#else
	int len, c;

	comp_reset();
	len = 0;
	buf[0] = '\0';
	if (prefill && prefill[0]) {
		len = (int)strlen(prefill);
		if (len >= bufsz)
			len = bufsz - 1;
		memcpy(buf, prefill, len);
		buf[len] = '\0';
	}
	draw_prompt(prompt, buf);

	for (;;) {
		c = readkey();
		if (c == '\r' || c == '\n')
			break;
		if (c == 0x1b || c < 0) {
			buf[0] = '\0';
			return;
		}
		if (c == '\t') {
			if (comp)
				len = comp(buf, bufsz, len);
			draw_prompt(prompt, buf);
			continue;
		}
		comp_reset(); /* any other key ends the completion cycle */
		if ((c == BACKSPACE || c == '\b') && len > 0) {
			buf[--len] = '\0';
			draw_prompt(prompt, buf);
			continue;
		}
		if (c >= ' ' && c < 0x7f && len < bufsz - 1) {
			buf[len++] = (char)c;
			buf[len] = '\0';
			draw_prompt(prompt, buf);
		}
	}
	buf[len] = '\0';
#endif
}

static
char *rtrim(char *s)
{
    char *back = s + strlen(s);

    while(isspace(*--back));
    *(back+1) = '\0';
    return s;
}

static void
read_cmd(void)
{
	char *s;
	char cmd[512];
	char path[PATH_MAX];
	const char *arg;
	const char *home;

	read_str(":", cmd, sizeof(cmd), NULL, comp_path);
	if (cmd[0] == '\0')
		return;
#ifdef USE_READLINE
	add_history(cmd);
#endif
	s = rtrim(cmd);

	/* trim command */
	if (strcmp(s, "cd") == 0) {
		/* bare :cd — go home */
		home = getenv("HOME");
		nav_to(home ? home : "/");
		return;
	}

	if (strncmp(s, "cd ", 3) == 0) {
		arg = s + 3;
		while (*arg == ' ')
			arg++;
		if (arg[0] == '~' && (arg[1] == '/' || arg[1] == '\0')) {
			home = getenv("HOME");
			if (home)
				snprintf(path, sizeof(path), "%s%s", home,
					 arg + 1);
			else
				snprintf(path, sizeof(path), "%s", arg);
		} else {
			snprintf(path, sizeof(path), "%s", arg);
		}
		nav_to(path);
		return;
	}

	/* quit application */
	if (strncmp(s, "q", 1) == 0 || strncmp(s, "Q", 1) == 0) {
		cleanup();
		free(g.ents);
		free(g.pents);
		exit(0);
	}

	if (strcmp(s, "sh") == 0)
		spawn_shell();
	else if (needstty(cmd))
		run_tty(cmd);
	else
		run_capture(cmd);
}

static void
search_jump(int dir)
{
	int i, count;

	if (!g.have_search || g.search[0] == '\0' || g.nent == 0)
		return;
	i = (g.sel + dir + g.nent) % g.nent;
	for (count = 0; count < g.nent; count++) {
		if (strstr(g.ents[i].name, g.search)) {
			g.sel = i;
			g.have_msg = 0;
			return;
		}
		i = (i + dir + g.nent) % g.nent;
	}
	snprintf(g.msg, sizeof(g.msg), "no match: %s", g.search);
	g.have_msg = 1;
}

static void
read_search(void)
{
	char buf[NAME_MAX + 1];
	int len, c;

	cursor_at(g.rows, 1);
	fputs(ESC_NRM ESC_EL "/", stdout);
	fflush(stdout);

	len = 0;
	for (;;) {
		c = readkey();
		if (c == '\r' || c == '\n')
			break;
		if (c == 0x1b || c < 0)
			return; /* aborted: the previous search is kept */
		if ((c == 0x7f || c == '\b') && len > 0) {
			len--;
			fputs("\b \b", stdout);
			fflush(stdout);
			continue;
		}
		if (c >= ' ' && c < 0x7f && len < NAME_MAX) {
			buf[len++] = (char)c;
			putchar(c);
			fflush(stdout);
		}
	}
	buf[len] = '\0';
	if (len == 0)
		return;
	memcpy(g.search, buf, (size_t)len + 1);
	g.have_search = 1;
	g.search_dim = 1;
	search_jump(1);
}

/* Save active state into tabs[curtab]. */
static void
tab_save(void)
{
	Tab *t = &tabs[curtab];
	int i;

	snprintf(t->cwd, sizeof(t->cwd), "%s", g.cwd);
	t->sel = g.sel;
	t->top = g.top;
	snprintf(t->search, sizeof(t->search), "%s", g.search);
	t->have_search = g.have_search;
	t->search_dim = g.search_dim;
	for (i = 0; i < 26; i++)
		t->marks[i] = g.marks[i];
}

/* Restore tabs[idx] into active state and reload its directory. */
static void
tab_load(int idx)
{
	Tab *t = &tabs[idx];
	int i;

	curtab = idx;
	strncpy(g.cwd, t->cwd, PATH_MAX - 1);
	g.cwd[PATH_MAX - 1] = '\0';
	g.sel = t->sel;
	g.top = t->top;
	strncpy(g.search, t->search, NAME_MAX);
	g.search[NAME_MAX] = '\0';
	g.have_search = t->have_search;
	g.search_dim = t->search_dim;
	for (i = 0; i < 26; i++)
		g.marks[i] = t->marks[i];
	g.visual = 0;
	g.pending_g = 0;
	g.ppath[0] = '\0';
	g.have_msg = 0;

	/* the directory of a tab can be removed while another tab is up */
	if (chdir(g.cwd) < 0 || load_dir(g.cwd) < 0)
		climb_to_live();
	if (g.sel >= g.nent)
		g.sel = g.nent > 0 ? g.nent - 1 : 0;
}

/* Open a new tab at path, inserted after the current tab. */
static void
tab_new(const char *path)
{
	char resolved[PATH_MAX];
	char *r;
	int i;

	if (ntabs >= MAXTABS) {
		snprintf(g.msg, sizeof(g.msg), "tab limit reached (%d)",
			 MAXTABS);
		g.have_msg = 1;
		return;
	}
	r = resolve(path, resolved);
	if (!r) {
		snprintf(g.msg, sizeof(g.msg), "%s: %s", path, strerror(errno));
		g.have_msg = 1;
		return;
	}

	tab_save();

	for (i = ntabs; i > curtab + 1; i--)
		tabs[i] = tabs[i - 1];
	ntabs++;
	curtab++;

	{
		Tab *t = &tabs[curtab];
		snprintf(t->cwd, sizeof(t->cwd), "%s", resolved);
		t->sel = 0;
		t->top = 0;
		t->search[0] = '\0';
		t->have_search = 0;
		t->search_dim = 0;
		for (i = 0; i < 26; i++)
			t->marks[i] = -1;
	}
	tab_load(curtab);
}

/* Close the current tab and switch to the adjacent one. */
static void
tab_close(void)
{
	int i;

	if (ntabs <= 1) {
		snprintf(g.msg, sizeof(g.msg), "only one tab");
		g.have_msg = 1;
		return;
	}
	for (i = curtab; i < ntabs - 1; i++)
		tabs[i] = tabs[i + 1];
	ntabs--;
	if (curtab >= ntabs)
		curtab = ntabs - 1;
	tab_load(curtab);
}

/* Resolve the bookmarks file path honouring XDG_DATA_HOME. */
static void
bookmark_path(char *buf, size_t bufsz)
{
	const char *xdg = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");

	if (xdg && xdg[0])
		snprintf(buf, bufsz, "%s/sfx/bookmarks", xdg);
	else if (home)
		snprintf(buf, bufsz, "%s/.local/share/sfx/bookmarks", home);
	else
		snprintf(buf, bufsz, "/tmp/sfx-bookmarks");
}

/* Load bookmarks from disk into the bookmarks[] array. */
static void
bookmark_load(void)
{
	char bpath[PATH_MAX];
	char line[PATH_MAX + 4];
	FILE *f;
	int idx, n;

	bookmark_path(bpath, sizeof(bpath));
	f = fopen(bpath, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		n = (int)strlen(line);
		if (n < 3 || line[0] < 'a' || line[0] > 'z' || line[1] != ' ')
			continue;
		idx = line[0] - 'a';
		if (line[n - 1] == '\n')
			line[n - 1] = '\0';
		snprintf(bookmarks[idx], PATH_MAX, "%s", line + 2);
	}
	fclose(f);
}

/* Write the bookmarks[] array to disk, creating the directory if needed. */
static void
bookmark_save(void)
{
	char bpath[PATH_MAX], dir[PATH_MAX];
	char *p;
	FILE *f;
	int i;

	bookmark_path(bpath, sizeof(bpath));
	strncpy(dir, bpath, PATH_MAX - 1);
	dir[PATH_MAX - 1] = '\0';
	p = strrchr(dir, '/');
	if (p) {
		*p = '\0';
		mkdir(dir, 0700); /* no-op if already exists */
	}

	f = fopen(bpath, "w");
	if (!f) {
		snprintf(g.msg, sizeof(g.msg), "bookmarks: %s",
			 strerror(errno));
		g.have_msg = 1;
		return;
	}
	for (i = 0; i < 26; i++) {
		if (bookmarks[i][0])
			fprintf(f, "%c %s\n", 'a' + i, bookmarks[i]);
	}
	fclose(f);
}

/* Set bookmark idx to the current directory and persist it. */
static void
bookmark_set(int idx)
{
	snprintf(bookmarks[idx], PATH_MAX, "%s", g.cwd);
	bookmark_save();
	snprintf(g.msg, sizeof(g.msg), "bookmark '%c' -> %s", 'A' + idx, g.cwd);
	g.have_msg = 1;
}

/* Jump to bookmark idx, or show an error if it is not set. */
static void
bookmark_jump(int idx)
{
	if (bookmarks[idx][0] == '\0') {
		snprintf(g.msg, sizeof(g.msg), "bookmark '%c' not set",
			 'A' + idx);
		g.have_msg = 1;
		return;
	}
	nav_to(bookmarks[idx]);
}

static void
cleanup(void)
{
	cookmode();
	fputs(ESC_NRM ESC_ED ESC_HOME ESC_SHOW, stdout);
	fflush(stdout);
}

int
main(int argc, char *argv[])
{
	const char *start;
	struct sigaction sa;
	int c, half, full, i;

	if (argc > 2) {
		fprintf(stderr, "usage: sfx [directory]\n");
		return 1;
	}
	start = argc == 2 ? argv[1] : ".";

	g.ents = malloc(MAXENT * sizeof(*g.ents));
	g.pents = malloc(MAXENT * sizeof(*g.pents));
	if (!g.ents || !g.pents) {
		fprintf(stderr, "sfx: out of memory\n");
		return 1;
	}
	for (i = 0; i < 26; i++)
		g.marks[i] = -1;
	g.showdot = SHOWHIDDEN;
	measure_cols(); /* column floors, in case the first load fails */

	/*
	 * No SA_RESTART for the window-size signal, so that it cuts the
	 * idle poll() short and a resize is answered at once. The reads
	 * in readkey() retry on EINTR themselves, so a prompt that is
	 * open at the time is not disturbed.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_sigwinch;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGWINCH, &sa, NULL);

	signal(SIGTERM, handle_exit);
	signal(SIGINT, handle_exit);
	signal(SIGPIPE, SIG_IGN);

	rawmode();
	query_dims();
	nav_to(start);
	ntabs = 1;
	curtab = 0;
	tab_save();
	bookmark_load();
	draw();

	for (;;) {
		if (resize_pending) {
		refresh:
			resize_pending = 0;
			query_dims();
			draw();
		}

		/*
		 * Idle until a key arrives, re-reading the listing when
		 * a watched directory has changed meanwhile. A visual
		 * selection suspends the check, because its endpoints
		 * are entry positions and a reload would move them.
		 */
		if (!waitkey(REFRESHMS > 0 ? REFRESHMS : -1)) {
			if (!g.visual && dir_stale())
				autorefresh();
			continue;
		}

		c = readkey();

		/*
		 * The terminal is gone. SIGHUP reaches only the
		 * foreground group, so sfx does not get it when the
		 * terminal closes while a :sh shell is running.
		 */
		if (c < 0) {
			cleanup();
			return 1;
		}

		/* consume the second key of a g-prefixed sequence */
		if (g.pending_g) {
			g.pending_g = 0;
			if (c == 'g') {
				g.sel = 0;
				g.top = 0;
				g.have_msg = 0;
				g.search_dim = 0;
				draw();
			} else if (c == 't') {
				tab_save();
				tab_load((curtab + 1) % ntabs);
				draw();
			} else if (c == 'T') {
				tab_save();
				tab_load((curtab - 1 + ntabs) % ntabs);
				draw();
			}
			continue;
		}

		/* the output pane owns Enter until it is dismissed */
		if (g.nout > 0 && (c == '\r' || c == '\n')) {
			clear_out();
			draw();
			continue;
		}

		half = (g.rows - 1) / 2;
		full = g.rows - 1;

		switch (c) {
		case 'R':
			reload_dir();
			g.ppath[0] = '\0'; /* force preview reload */
			fputs(ESC_ED, stdout); /* wipe stray output */
			goto refresh;

		case 3: /* Ctrl-C */
			cleanup();
			free(g.ents);
			free(g.pents);
			return 0;

		case 0x1b: /* ESC */
			if (g.visual) {
				g.visual = 0;
				draw();
			}
			break;

		case 'j': /* FALLTHROUGH */
		case KEY_DOWN:
			if (g.sel < g.nent - 1) {
				g.sel++;
				g.have_msg = 0;
				g.search_dim = 0;
				draw();
			}
			break;

		case 'k': /* FALLTHROUGH */
		case KEY_UP:
			if (g.sel > 0) {
				g.sel--;
				g.have_msg = 0;
				g.search_dim = 0;
				draw();
			}
			break;

		case '\r': /* FALLTHROUGH */
		case '\n': /* FALLTHROUGH */
		case 'l':
			g.search_dim = 0;
			open_entry();
			draw();
			break;

		case BACKSPACE: /* FALLTHROUGH */
		case 'h': {
			char par[PATH_MAX];
			char *p;

			strncpy(par, g.cwd, sizeof(par) - 1);
			par[sizeof(par) - 1] = '\0';
			p = strrchr(par, '/');
			if (p == par)
				p[1] = '\0'; /* root: keep "/" */
			else if (p)
				p[0] = '\0';
			g.search_dim = 0;
			nav_to(par);
			draw();
		} break;

		case 'g':
			g.pending_g = 1;
			break;

		case KEY_HOME:
			g.sel = 0;
			g.top = 0;
			g.have_msg = 0;
			g.search_dim = 0;
			draw();
			break;

		case 'G': /* FALLTHROUGH */
		case KEY_END:
			g.sel = g.nent > 0 ? g.nent - 1 : 0;
			g.have_msg = 0;
			g.search_dim = 0;
			draw();
			break;

		case 4: /* Ctrl-D */
			g.sel += half;
			if (g.sel >= g.nent)
				g.sel = g.nent > 0 ? g.nent - 1 : 0;
			g.have_msg = 0;
			g.search_dim = 0;
			draw();
			break;

		case 21: /* Ctrl-U */
			g.sel -= half;
			if (g.sel < 0)
				g.sel = 0;
			g.have_msg = 0;
			g.search_dim = 0;
			draw();
			break;

		case 6: /* Ctrl-F */ /* FALLTHROUGH */
		case KEY_PGDN:
			g.sel += full;
			if (g.sel >= g.nent)
				g.sel = g.nent > 0 ? g.nent - 1 : 0;
			g.have_msg = 0;
			g.search_dim = 0;
			draw();
			break;

		case 2: /* Ctrl-B */ /* FALLTHROUGH */
		case KEY_PGUP:
			g.sel -= full;
			if (g.sel < 0)
				g.sel = 0;
			g.have_msg = 0;
			g.search_dim = 0;
			draw();
			break;

		case 12: /* Ctrl-L */
			query_dims();
			draw();
			break;

		case 'V':
			if (g.visual) {
				g.visual = 0;
			} else {
				g.visual = 1;
				g.vanchor = g.sel;
			}
			draw();
			break;

		case 'm':
			yank_move();
			g.visual = 0;
			draw();
			break;

		case 'M': {
			int mk = readkey();
			if (mk >= 'a' && mk <= 'z')
				g.marks[mk - 'a'] = g.sel;
			else if (mk >= 'A' && mk <= 'Z')
				bookmark_set(mk - 'A');
			draw();
		} break;

		case '\'': {
			int mk = readkey();
			if (mk >= 'a' && mk <= 'z' && g.marks[mk - 'a'] >= 0) {
				g.sel = g.marks[mk - 'a'];
				if (g.sel >= g.nent)
					g.sel = g.nent > 0 ? g.nent - 1 : 0;
				g.have_msg = 0;
				draw();
			} else if (mk >= 'A' && mk <= 'Z') {
				bookmark_jump(mk - 'A');
				draw();
			}
		} break;

		case 'r':
			rename_entry();
			draw();
			break;

		case 'd':
			if (g.visual) {
				delete_visual();
				g.visual = 0;
			} else {
				delete_entry();
			}
			draw();
			break;

		case 'y':
			yank_copy();
			g.visual = 0;
			draw();
			break;

		case 'p':
			g.visual = 0; /* a reload moves its endpoints */
			paste_entries();
			draw();
			break;

		case 't':
			tab_new(g.cwd);
			draw();
			break;

		case 'T': {
			const char *home = getenv("HOME");
			tab_new(home ? home : "/");
			draw();
		} break;

		case 'x':
			tab_close();
			draw();
			break;

		case 'H':
			g.showdot = !g.showdot;
			g.visual = 0;
			g.search_dim = 0;
			reload_dir();
			g.ppath[0] = '\0'; /* force preview reload */
			snprintf(g.msg, sizeof(g.msg), "hidden files %s",
				 g.showdot ? "shown" : "hidden");
			g.have_msg = 1;
			draw();
			break;

		case '|':
			g.split = !g.split;
			g.ppath[0] = '\0'; /* force preview reload */
			draw();
			break;

		case ':':
			read_cmd();
			draw();
			break;

		case '/':
			read_search();
			draw();
			break;

		case 'n':
			search_jump(1);
			draw();
			break;

		case 'N':
			search_jump(-1);
			draw();
			break;

		default:
			break;
		}
	}
}
