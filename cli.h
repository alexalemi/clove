/* cli.h -- the clove command: script runner, REPL, line editor, nREPL server,
 * subcommands, main().
 *
 * Copyright (c) 2026 Alex Alemi and contributors.
 * SPDX-License-Identifier: EPL-1.0
 *
 * clove.c includes this last, unless CLOVE_NO_MAIN is defined.
 */

/* ───── REPL ─────────────────────────────────────────────────────────── */

/* Script mode: read entire stream, eval every form, print nothing but what
 * the script prints itself (babashka-style). Errors abort with status 1. */
static int run_stream(CloveEnv *env, FILE *f, const char *name) {
    /* volatile: src must survive the longjmp from clove_error intact. */
    char * volatile src = NULL;
    if (setjmp(err_jmp) != 0) {
        print_error();
        vsp = 0;
        eval_sp = 0;
        vm_tsp = 0;
        free(src);
        return 1;
    }
    SBuf sb = {0};   /* an out-of-memory error here leaks sb; the process exits */
    sb_read_all(&sb, f);
    src = sb.data;
    rd_line = 1;   /* track source lines for error traces */
    rd_file_cell = mk_str(name, strlen(name));
    err_src_text = src;            /* retained for error display */
    const char *p = src;
    while (*p) {
        skip_ws(&p);
        if (!*p) break;
        Clove *form = read_form(&p);
        if (!form) break;
        eval(env, form);
    }
    rd_line = 0;
    /* src intentionally retained: error rendering may need it later */
    return 0;
}



/* ───── Interactive REPL: line editor ────────────────────────────────── */

/* linenoise-style: raw termios, editing keys, persistent history, tab
 * completion against live root bindings, live syntax highlighting,
 * paren-balance multiline, *1 *2 *3 result history. Zero dependencies. */

#ifndef _WIN32
#include <termios.h>
#endif

#define RL_MAX 65536
#define HIST_MAX 512
static char *rl_hist[HIST_MAX];
static int rl_hist_n;

/* History file: one entry per line. Multi-line forms are escaped in the v2
 * format (first line "#clove-history-v2": newline → \n, backslash → \\);
 * an older plain file is read as-is and rewritten as v2. */
#define HIST_V2 "#clove-history-v2"
static bool hist_path(char *path, size_t n) {
    const char *home = getenv("HOME");
    if (!home) return false;
    snprintf(path, n, "%s/.clove_history", home);
    return true;
}
static void hist_write_entry(FILE *f, const char *s) {
    for (; *s; s++) {
        if (*s == '\n') fputs("\\n", f);
        else if (*s == '\\') fputs("\\\\", f);
        else if (*s != '\r') fputc(*s, f);
    }
    fputc('\n', f);
}
static void hist_push(char *s) {
    if (rl_hist_n == HIST_MAX) {
        free(rl_hist[0]);
        memmove(rl_hist, rl_hist + 1, sizeof(char *) * (HIST_MAX - 1));
        rl_hist_n--;
    }
    rl_hist[rl_hist_n++] = s;
}

/* History is private: create it 0600 (and tighten a file made before that). */
static FILE *hist_open(const char *path, bool append) {
#ifdef _WIN32
    return fopen(path, append ? "a" : "w");
#else
    int fd = open(path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0600);
    if (fd < 0) return NULL;
    fchmod(fd, 0600);
    FILE *f = fdopen(fd, append ? "a" : "w");
    if (!f) close(fd);
    return f;
#endif
}

static void hist_load(void) {
    char path[1024];
    if (!hist_path(path, sizeof path)) return;
    FILE *f = fopen(path, "r");
    if (!f) {   /* carry over the history from before the cljc → clove rename */
        char old[1024];
        snprintf(old, sizeof old, "%s/.cljc_history", getenv("HOME"));
        if (rename(old, path) == 0) f = fopen(path, "r");
    }
    if (!f) return;
    SBuf line = {0};
    bool v2 = false, first = true;
    int c;
    for (;;) {
        line.len = 0;
        while ((c = fgetc(f)) != EOF && c != '\n') sb_putc(&line, (char)c);
        if (c == EOF && line.len == 0) break;
        sb_putc(&line, 0);
        size_t n = strlen(line.data);
        while (n && line.data[n-1] == '\r') line.data[--n] = 0;
        if (first) { first = false; if (!strcmp(line.data, HIST_V2)) { v2 = true; continue; } }
        if (!n) continue;
        char *e = malloc(n + 1);
        if (!e) break;
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {
            if (v2 && line.data[i] == '\\' && i + 1 < n) {
                i++;
                e[k++] = line.data[i] == 'n' ? '\n' : line.data[i];
            } else e[k++] = line.data[i];
        }
        e[k] = 0;
        hist_push(e);
    }
    free(line.data);
    fclose(f);
    if (!v2 && rl_hist_n) {   /* upgrade the file in place */
        FILE *w = hist_open(path, false);
        if (w) {
            fputs(HIST_V2 "\n", w);
            for (int i = 0; i < rl_hist_n; i++) hist_write_entry(w, rl_hist[i]);
            fclose(w);
        }
    }
}

static void hist_add(const char *line) {
    if (!*line) return;
    if (rl_hist_n && !strcmp(rl_hist[rl_hist_n-1], line)) return;
    hist_push(strdup(line));
    char path[1024];
    if (!hist_path(path, sizeof path)) return;
    FILE *f = hist_open(path, true);
    if (!f) return;
    fseek(f, 0, SEEK_END);
    if (ftell(f) == 0) fputs(HIST_V2 "\n", f);
    hist_write_entry(f, line);
    fclose(f);
}

/* ───── Line editor ─────────────────────────────────────────────────────
 * A multi-line editor for the REPL: Enter submits a complete form and
 * otherwise opens an indented new line; Alt-Enter / Ctrl-J always add a
 * line. Brackets and quotes auto-pair, pastes arrive verbatim (bracketed
 * paste), the arglists of the call around the cursor show dimly after the
 * text, and history holds whole multi-line forms. Emacs-style keys by
 * default; vi mode (insert + normal, operators, text objects, counts, undo,
 * dot-repeat) when ~/.inputrc says `set editing-mode vi`, CLOVE_EDIT_MODE=vi
 * is set, or (clove/edit-mode! :vi) runs. The frame is redrawn whole on
 * every key: the buffer's rows are computed from the terminal width, so
 * wrapped and multi-line input both stay put. */

/* Key codes above the byte range for decoded escape sequences. */
enum { K_ESC = 0x1b, K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DEL,
       K_PGUP, K_PGDN, K_CLEFT, K_CRIGHT, K_ALT_ENTER, K_ALT_B, K_ALT_F, K_ALT_D,
       K_ALT_BS, K_PASTE, K_NONE };

/* Scan state of a buffer prefix: inside a string, a comment, and the stack of
 * open brackets with their columns (for indentation and arglist hints). A
 * backslash outside a string starts a char literal (\( is not a paren). */
typedef struct { bool in_str, in_com; int depth; long open_at[64]; } EdScan;
static void ed_scan(const char *s, size_t n, EdScan *sc) {
    memset(sc, 0, sizeof *sc);
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (sc->in_com) { if (c == '\n') sc->in_com = false; continue; }
        if (sc->in_str) {
            if (c == '\\' && i + 1 < n) i++;
            else if (c == '"') sc->in_str = false;
            continue;
        }
        if (c == '\\') { if (i + 1 < n) i++; continue; }
        if (c == '"') sc->in_str = true;
        else if (c == ';') sc->in_com = true;
        else if (c == '(' || c == '[' || c == '{') {
            if (sc->depth < 64) sc->open_at[sc->depth] = (long)i;
            sc->depth++;
        } else if (c == ')' || c == ']' || c == '}') {
            if (sc->depth > 0) sc->depth--;
        }
    }
}

/* Index of the bracket matching `target`; -1 = none, -2 = orphan closer.
 * *mismatch set when the pair's TYPES disagree: ( closed by ] etc. */
static bool rl_pair_ok(char open, char close) {
    return (open == '(' && close == ')') ||
           (open == '[' && close == ']') ||
           (open == '{' && close == '}');
}

static long rl_match(const char *buf, long target, bool *mismatch) {
    long stack[256];
    int sp = 0;
    bool in_str = false, in_com = false;
    *mismatch = false;
    for (long i = 0; buf[i]; i++) {
        char c = buf[i];
        if (in_com) { if (c == '\n') in_com = false; continue; }
        if (in_str) {
            if (c == '\\' && buf[i+1]) i++;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '\\') { if (buf[i+1]) i++; continue; }   /* char literal */
        if (c == '"') in_str = true;
        else if (c == ';') in_com = true;
        else if (strchr("([{", c)) { if (sp < 256) stack[sp++] = i; }
        else if (strchr(")]}", c)) {
            if (sp > 0) {
                long open = stack[--sp];
                if (i == target || open == target) {
                    *mismatch = !rl_pair_ok(buf[open], c);
                    return i == target ? open : i;
                }
            } else if (i == target) return -2;   /* closer with no opener */
        }
    }
    return -1;
}

/* A newline inside highlighted output: reset, move to the next row, draw
 * the continuation prompt, and resume the color the text was in. */
static void ed_hl_nl(SBuf *out, const char *cont, const char *color) {
    sb_puts(out, "\x1b[0m\r\n");
    sb_puts(out, cont);
    if (color) sb_puts(out, color);
}

/* Render the buffer with syntax highlighting into out; the bracket pair
 * (hl_a, hl_b) renders in reverse video — red when hl_bad (mismatched
 * types or an orphan closer). Newlines start a row with `cont`. */
static void rl_highlight(const char *buf, SBuf *out, long hl_a, long hl_b,
                         bool hl_bad, const char *cont) {
    const char *p = buf;
    while (*p) {
        long off = (long)(p - buf);
        if (*p == '\n') { ed_hl_nl(out, cont, NULL); p++; continue; }
        if ((off == hl_a || off == hl_b) && strchr("()[]{}", *p)) {
            sb_puts(out, hl_bad ? "\x1b[7;31;1m" : "\x1b[7;1m");
            sb_putc(out, *p++);
            sb_puts(out, "\x1b[0m");
            continue;
        }
        if (*p == ';') {                                /* comment, to end of line */
            sb_puts(out, "\x1b[2m");
            while (*p && *p != '\n') sb_putc(out, *p++);
            sb_puts(out, "\x1b[0m");
        } else if (*p == '"') {                          /* string */
            sb_puts(out, "\x1b[32m");
            sb_putc(out, *p++);
            while (*p && *p != '"') {
                if (*p == '\n') { ed_hl_nl(out, cont, "\x1b[32m"); p++; continue; }
                if (*p == '\\' && p[1] && p[1] != '\n') { sb_putc(out, *p++); }
                sb_putc(out, *p++);
            }
            if (*p) sb_putc(out, *p++);
            sb_puts(out, "\x1b[0m");
        } else if (*p == '\\' && p[1] && p[1] != '\n') { /* char literal */
            sb_puts(out, "\x1b[32m");
            sb_putc(out, *p++);
            sb_putc(out, *p++);
            while (isalnum((unsigned char)*p)) sb_putc(out, *p++);   /* \newline, A */
            sb_puts(out, "\x1b[0m");
        } else if (*p == ':' && is_sym_char((unsigned char)p[1])) {  /* keyword */
            sb_puts(out, "\x1b[36m");
            while (is_sym_char((unsigned char)*p)) sb_putc(out, *p++);
            sb_puts(out, "\x1b[0m");
        } else if (isdigit((unsigned char)*p) ||
                   ((*p == '-' || *p == '+') && isdigit((unsigned char)p[1]))) {
            sb_puts(out, "\x1b[33m");                    /* number */
            sb_putc(out, *p++);
            while (is_sym_char((unsigned char)*p)) sb_putc(out, *p++);
            sb_puts(out, "\x1b[0m");
        } else if (strchr("()[]{}", *p)) {               /* delimiters */
            sb_puts(out, "\x1b[2m");
            sb_putc(out, *p++);
            sb_puts(out, "\x1b[0m");
        } else if (is_sym_char((unsigned char)*p)) {     /* a whole symbol at once */
            while (is_sym_char((unsigned char)*p)) sb_putc(out, *p++);
        } else sb_putc(out, *p++);
    }
}

/* Raw-mode enter/exit, one implementation per platform. On Windows the
 * console is switched to VT input (arrow keys arrive as ESC [ sequences,
 * exactly what the shared editing loop parses) + VT output (the ANSI
 * colors/redraws render); Windows 10+ only — older consoles fall back to
 * plain line input. */
#ifdef _WIN32
typedef struct { DWORD in0, out0; } RlTermState;
static bool rl_raw_enter(RlTermState *st) {
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE), hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(hin, &st->in0) || !GetConsoleMode(hout, &st->out0))
        return false;                                  /* redirected: not a console */
    if (!SetConsoleMode(hin, (st->in0 & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
                                          ENABLE_PROCESSED_INPUT))
                             | ENABLE_VIRTUAL_TERMINAL_INPUT)) {
        return false;                                  /* pre-VT console */
    }
    if (!SetConsoleMode(hout, st->out0 | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        SetConsoleMode(hin, st->in0);
        return false;
    }
    return true;
}
static void rl_raw_exit(RlTermState *st) {
    SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), st->in0);
    SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), st->out0);
}
static int ed_getbyte(void) {
    unsigned char c; DWORD n = 0;
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &c, 1, &n, NULL) || n != 1) return -1;
    return c;
}
/* a keypress waiting within ms? (key-up/focus/mouse events don't count) */
static bool ed_pending(int ms) {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD t0 = GetTickCount();
    for (;;) {
        INPUT_RECORD r[16]; DWORD n = 0;
        if (PeekConsoleInputW(h, r, 16, &n) && n) {
            for (DWORD i = 0; i < n; i++)
                if (r[i].EventType == KEY_EVENT && r[i].Event.KeyEvent.bKeyDown) return true;
            ReadConsoleInputW(h, r, n, &n);             /* drop the non-key events */
        }
        if (GetTickCount() - t0 >= (DWORD)ms) return false;
        Sleep(1);
    }
}
#else
typedef struct { struct termios orig; } RlTermState;
static bool rl_raw_enter(RlTermState *st) {
    if (tcgetattr(0, &st->orig) == -1) return false;   /* not a tty */
    struct termios raw = st->orig;
    raw.c_iflag &= (tcflag_t)~(ICRNL | IXON);          /* Enter is \r, Ctrl-J is \n */
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | ISIG | IEXTEN);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSAFLUSH, &raw);
    return true;
}
static void rl_raw_exit(RlTermState *st) { tcsetattr(0, TCSAFLUSH, &st->orig); }
static int ed_getbyte(void) { return raw_getc(); }
static bool ed_pending(int ms) { return raw_pending(ms); }
#endif

/* ── edit mode: emacs or vi ── */
static bool ed_ieq(const char *a, const char *b) {
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) a++, b++;
    return !*a && !*b;
}
static int ed_mode_cfg = -1;            /* -1 unknown, 0 emacs, 1 vi */
static bool ed_vi_mode(void) {
    if (ed_mode_cfg >= 0) return ed_mode_cfg == 1;
    const char *e = getenv("CLOVE_EDIT_MODE");
    if (e && *e) return (ed_mode_cfg = (!strcmp(e, "vi") || !strcmp(e, "vim"))) == 1;
    ed_mode_cfg = 0;
    /* readline users already said it once: honor `set editing-mode vi` */
    char path[1024];
    const char *ir = getenv("INPUTRC"), *home = getenv("HOME");
    if (ir && *ir) snprintf(path, sizeof path, "%s", ir);
    else if (home) snprintf(path, sizeof path, "%s/.inputrc", home);
    else return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char a[64], b[64], c[64];
        if (line[0] == '#') continue;
        if (sscanf(line, "%63s %63s %63s", a, b, c) == 3 && !strcmp(a, "set") &&
            ed_ieq(b, "editing-mode"))
            ed_mode_cfg = ed_ieq(c, "vi") ? 1 : 0;
    }
    fclose(f);
    return ed_mode_cfg == 1;
}

/* ── the editor state ── */
#define ED_UNDO_MAX 64
typedef struct { char *text; size_t pos; } EdSnap;
typedef struct {
    char *buf; size_t len, cap, pos;
    const char *prompt;
    int pw;                       /* prompt display width */
    int prev_crow;                /* cursor row (from the frame top) last drawn */
    bool vi, normal;              /* vi mode / in its normal (command) state */
    bool typing;                  /* in a run of typed chars (one undo group) */
    EdSnap undo[ED_UNDO_MAX]; int nundo;
    EdSnap redo[ED_UNDO_MAX]; int nredo;
    int hidx;                     /* history cursor (rl_hist_n = the live line) */
    char *saved;                  /* the live line while browsing history */
    int pending_count;
} Ed;

static char *ed_yank;             /* kill/yank register, shared across lines */
static bool ed_yank_lines;        /* yanked whole lines (vi linewise) */

/* Key replay queue (vi `.`) and recording of the last change. */
static int ed_q[512]; static int ed_qh, ed_qt;
static int ed_rec[512]; static int ed_nrec; static bool ed_recording;
static int ed_last[512]; static int ed_nlast;

static int ed_vis_width(const char *s) {   /* columns, ignoring ANSI escapes */
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == 0x1b && p[1] == '[') {
            p += 2;
            while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++;
            if (!*p) break;
            continue;
        }
        if ((*p & 0xC0) != 0x80) w++;
    }
    return w;
}

static int ed_rawkey(bool vi) {
    int c = ed_getbyte();
    if (c != 0x1b) return c;
    if (!ed_pending(vi ? 25 : 40)) return K_ESC;
    int c1 = ed_getbyte();
    if (c1 == '[' || c1 == 'O') {
        char seq[16]; int n = 0;
        for (;;) {
            int d = ed_getbyte();
            if (d < 0) return K_NONE;
            if (n < 15) seq[n++] = (char)d;
            if (c1 == 'O' || (d >= 0x40 && d <= 0x7e)) break;
        }
        seq[n] = 0;
        if (!strcmp(seq, "A")) return K_UP;
        if (!strcmp(seq, "B")) return K_DOWN;
        if (!strcmp(seq, "C")) return K_RIGHT;
        if (!strcmp(seq, "D")) return K_LEFT;
        if (!strcmp(seq, "H") || !strcmp(seq, "1~") || !strcmp(seq, "7~")) return K_HOME;
        if (!strcmp(seq, "F") || !strcmp(seq, "4~") || !strcmp(seq, "8~")) return K_END;
        if (!strcmp(seq, "3~")) return K_DEL;
        if (!strcmp(seq, "5~")) return K_PGUP;
        if (!strcmp(seq, "6~")) return K_PGDN;
        if (!strcmp(seq, "1;5D") || !strcmp(seq, "1;3D")) return K_CLEFT;
        if (!strcmp(seq, "1;5C") || !strcmp(seq, "1;3C")) return K_CRIGHT;
        if (!strcmp(seq, "200~")) return K_PASTE;
        return K_NONE;
    }
    if (c1 == '\r' || c1 == '\n') return K_ALT_ENTER;
    if (!vi) {
        if (c1 == 'b') return K_ALT_B;
        if (c1 == 'f') return K_ALT_F;
        if (c1 == 'd') return K_ALT_D;
        if (c1 == 127 || c1 == 8) return K_ALT_BS;
        return K_NONE;
    }
    /* vi: Esc typed quickly before a command key is still Esc + that key */
    if (ed_qt < (int)(sizeof ed_q / sizeof *ed_q)) ed_q[ed_qt++] = c1;
    return K_ESC;
}

static int ed_key(Ed *e) {
    int k;
    if (ed_qh < ed_qt) {
        k = ed_q[ed_qh++];
        if (ed_qh == ed_qt) ed_qh = ed_qt = 0;
    } else {
        k = ed_rawkey(e->vi);
    }
    if (ed_recording && ed_nrec < (int)(sizeof ed_rec / sizeof *ed_rec)) ed_rec[ed_nrec++] = k;
    return k;
}

/* ── buffer primitives ── */
static void ed_snapshot_to(EdSnap *stack, int *n, Ed *e) {
    if (*n == ED_UNDO_MAX) { free(stack[0].text); memmove(stack, stack + 1, sizeof *stack * (ED_UNDO_MAX - 1)); (*n)--; }
    stack[*n].text = strdup(e->buf);
    stack[*n].pos = e->pos;
    (*n)++;
}
static void ed_save_undo(Ed *e) {   /* before a change: one undo step */
    ed_snapshot_to(e->undo, &e->nundo, e);
    while (e->nredo) free(e->redo[--e->nredo].text);
}
static void ed_restore(Ed *e, EdSnap *s) {
    size_t n = strlen(s->text);
    if (n >= e->cap) n = e->cap - 1;
    memcpy(e->buf, s->text, n); e->buf[n] = 0;
    e->len = n; e->pos = s->pos > n ? n : s->pos;
    free(s->text);
}
static void ed_undo(Ed *e) {
    if (!e->nundo) return;
    ed_snapshot_to(e->redo, &e->nredo, e);
    ed_restore(e, &e->undo[--e->nundo]);
}
static void ed_redo(Ed *e) {
    if (!e->nredo) return;
    ed_snapshot_to(e->undo, &e->nundo, e);
    ed_restore(e, &e->redo[--e->nredo]);
}

static bool ed_insert_n(Ed *e, const char *s, size_t n) {
    if (e->len + n >= e->cap) { fputs("\a", stdout); return false; }   /* full: bell, not a silent cut */
    memmove(e->buf + e->pos + n, e->buf + e->pos, e->len - e->pos + 1);
    memcpy(e->buf + e->pos, s, n);
    e->len += n; e->pos += n;
    return true;
}
static void ed_delete_range(Ed *e, size_t a, size_t b) {   /* [a, b) */
    if (a > b) { size_t t = a; a = b; b = t; }
    if (b > e->len) b = e->len;
    if (a >= b) return;
    memmove(e->buf + a, e->buf + b, e->len - b + 1);
    e->len -= b - a;
    if (e->pos > b) e->pos -= b - a;
    else if (e->pos > a) e->pos = a;
}
static void ed_set_yank(const char *s, size_t n, bool lines) {
    free(ed_yank);
    ed_yank = malloc(n + 1);
    if (!ed_yank) return;
    memcpy(ed_yank, s, n); ed_yank[n] = 0;
    ed_yank_lines = lines;
}
static void ed_set_text(Ed *e, const char *s) {
    size_t n = strlen(s);
    if (n >= e->cap) n = e->cap - 1;
    memcpy(e->buf, s, n); e->buf[n] = 0;
    e->len = e->pos = n;
}

/* UTF-8 aware cursor steps */
static size_t ed_next(Ed *e, size_t i) {
    if (i >= e->len) return e->len;
    i++;
    while (i < e->len && ((unsigned char)e->buf[i] & 0xC0) == 0x80) i++;
    return i;
}
static size_t ed_prev(Ed *e, size_t i) {
    if (i == 0) return 0;
    i--;
    while (i > 0 && ((unsigned char)e->buf[i] & 0xC0) == 0x80) i--;
    return i;
}
static size_t ed_bol(Ed *e, size_t i) { while (i > 0 && e->buf[i-1] != '\n') i--; return i; }
static size_t ed_eol(Ed *e, size_t i) { while (i < e->len && e->buf[i] != '\n') i++; return i; }
static int ed_col(Ed *e, size_t i) {          /* codepoints from line start */
    int c = 0;
    for (size_t j = ed_bol(e, i); j < i; j++) if (((unsigned char)e->buf[j] & 0xC0) != 0x80) c++;
    return c;
}
static size_t ed_at_col(Ed *e, size_t bol, int col) {   /* index of col on that line, clamped */
    size_t i = bol, eol = ed_eol(e, bol);
    while (col > 0 && i < eol) { i = ed_next(e, i); col--; }
    return i;
}

/* ── arglist hint: the call around the cursor ── */
typedef struct { const char *name; char *hint; } EdHint;
static EdHint ed_hints[64]; static int ed_nhints, ed_hint_rr;

/* arglists of a symbol as one line ("[f coll] [f val coll]"), or NULL;
 * looked up through the doc machinery under its own error frame (so a broken
 * docs file or an odd symbol can't longjmp out of the editor), then cached */
static const char *ed_arglists(CloveEnv *env, const char *sym, size_t n) {
    const char *name = intern(sym, n);
    for (int i = 0; i < ed_nhints; i++) if (ed_hints[i].name == name) return ed_hints[i].hint;
    char *hint = NULL;
    Clove *volatile info = NIL;
    ErrFrame fr;
    fr.prev = err_top; fr.vsp_save = vsp; fr.esp_save = eval_sp;
    fr.vm_tsp_save = vm_tsp; fr.ns_save = cur_reader_ns; fr.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL; fr.rd_line_save = rd_line;
    fr.rd_start_save = rd_line_start; fr.rd_file_save = rd_file_cell;
    err_top = &fr;
    if (setjmp(fr.jb) == 0) {
        Binding *ed = root_find(env_root(env), intern("clove/ensure-docs!", 18), NULL, false);
        if (ed && ed->value != NIL) apply(env_root(env), ed->value, NULL, 0);
        Clove *a1[1] = { mk_sym(name) };
        info = prim_doc_info(env_root(env), a1, 1);
        err_top = fr.prev;
    } else {
        err_top = fr.prev;
        vsp = fr.vsp_save; eval_sp = fr.esp_save; vm_tsp = fr.vm_tsp_save; cur_reader_ns = fr.ns_save; if (g_ns_binding && fr.nsvar_save) g_ns_binding->value = fr.nsvar_save;
        rd_line = fr.rd_line_save; rd_line_start = fr.rd_start_save;
        rd_file_cell = fr.rd_file_save;
        info = NIL;
    }
    Clove *v;
    if (info != NIL && info->tag == CLOVE_MAP &&
        map_find(info, mk_kw(intern("arglists", 8)), &v) && v != NIL &&
        (v->tag == CLOVE_LIST || v->tag == CLOVE_VECTOR)) {
        SBuf sb = {0};
        print_to(&sb, v, true);
        if (sb.data && sb.len >= 2 && (sb.data[0] == '(' || sb.data[0] == '[')) {
            sb.data[sb.len - 1] = 0;                      /* strip the outer ( ) */
            hint = strdup(sb.data + 1);
        }
        free(sb.data);
    }
    int slot;
    if (ed_nhints < 64) slot = ed_nhints++;
    else { slot = ed_hint_rr++ % 64; free(ed_hints[slot].hint); }
    ed_hints[slot].name = name;
    ed_hints[slot].hint = hint;
    return hint;
}

static CloveEnv *ed_env;   /* the REPL env, for hint lookups (NULL: no hints) */

static const char *ed_hint(Ed *e) {
    if (!ed_env) return NULL;
    EdScan sc;
    ed_scan(e->buf, e->pos, &sc);
    if (sc.in_str || sc.in_com || sc.depth == 0 || sc.depth > 64) return NULL;
    long o = sc.open_at[sc.depth - 1];
    if (e->buf[o] != '(') return NULL;
    size_t a = (size_t)o + 1, b = a;
    while (b < e->len && is_sym_char((unsigned char)e->buf[b])) b++;
    if (b == a || e->pos < b) return NULL;             /* still typing the head */
    if (isdigit((unsigned char)e->buf[a]) || e->buf[a] == ':') return NULL;
    return ed_arglists(ed_env, e->buf + a, b - a);
}

/* ── drawing ── */
static void ed_cont_prompt(Ed *e, SBuf *out) {
    sb_puts(out, "\x1b[2m");
    for (int i = 0; i < e->pw - 5; i++) sb_putc(out, ' ');
    sb_puts(out, e->pw >= 5 ? "...> " : "");
    sb_puts(out, "\x1b[0m");
}

/* Redraw the whole frame. final: no hint/highlight, cursor parked at the
 * end of the text, then a newline (the line was accepted). */
static void ed_render(Ed *e, bool final) {
    int cols = term_width();
    SBuf out = {0};
    if (e->prev_crow > 0) sb_printf(&out, "\x1b[%dA", e->prev_crow);
    sb_puts(&out, "\r\x1b[J");
    sb_puts(&out, e->prompt);
    SBuf cont = {0};
    ed_cont_prompt(e, &cont);
    long hl_a = -1, hl_b = -1;
    bool hl_bad = false;
    if (!final) {
        size_t pos = e->pos;
        if (pos > 0 && strchr(")]}", e->buf[pos - 1]) && e->buf[pos - 1]) hl_a = (long)pos - 1;
        else if (pos < e->len && strchr("([{", e->buf[pos])) hl_a = (long)pos;
        if (e->normal && pos < e->len && strchr(")]}", e->buf[pos])) hl_a = (long)pos;
        if (hl_a >= 0) {
            hl_b = rl_match(e->buf, hl_a, &hl_bad);
            if (hl_b == -2) { hl_b = -1; hl_bad = true; }
            else if (hl_b < 0) hl_a = -1;
        }
    }
    rl_highlight(e->buf, &out, hl_a, hl_b, hl_bad, cont.data ? cont.data : "");
    free(cont.data);
    /* geometry: rows per logical line, the cursor's (row, col) */
    size_t cpos = final ? e->len : e->pos;
    int total = 0, crow = 0, ccol = 0, lastw = 0;
    size_t i = 0;
    for (;;) {
        size_t eol = ed_eol(e, i);
        int w = e->pw;
        for (size_t j = i; j < eol; j++) if (((unsigned char)e->buf[j] & 0xC0) != 0x80) w++;
        int rows = (w - 1) / cols + 1;
        if (cpos >= i && cpos <= eol) {
            int c = e->pw + ed_col(e, cpos);
            if (c > 0 && c % cols == 0 && c == w) {     /* cursor just past a full row */
                if (eol == e->len) { crow = total + c / cols; ccol = 0; }
                else { crow = total + (c - 1) / cols; ccol = cols - 1; }
            } else { crow = total + c / cols; ccol = c % cols; }
        }
        total += rows;
        if (eol >= e->len) { lastw = w; break; }
        i = eol + 1;
    }
    int end_row = total - 1;
    const char *hint = (!final) ? ed_hint(e) : NULL;
    if (hint) {
        int used = lastw % cols;
        int avail = cols - used - 3;
        if (used != 0 && avail > 4) {
            int hw = (int)strlen(hint);
            sb_puts(&out, "\x1b[2m  ");
            if (hw <= avail) sb_puts(&out, hint);
            else { SBuf t = {0}; sb_puts(&t, hint); t.data[avail - 1] = 0; sb_puts(&out, t.data); sb_puts(&out, "…"); free(t.data); }
            sb_puts(&out, "\x1b[0m");
        }
    }
    if (crow > end_row) { sb_puts(&out, "\r\n"); end_row++; }   /* make the row the cursor needs */
    sb_puts(&out, "\r");
    if (end_row - crow > 0) sb_printf(&out, "\x1b[%dA", end_row - crow);
    if (ccol > 0) sb_printf(&out, "\x1b[%dC", ccol);
    if (final) sb_puts(&out, "\r\n");
    fwrite(out.data, 1, out.len, stdout);
    fflush(stdout);
    free(out.data);
    e->prev_crow = final ? 0 : crow;
}

/* Something was printed below the frame (completion list): start a fresh
 * frame under it. */
static void ed_below(Ed *e) {
    e->pos = e->len;
    ed_render(e, true);
}

/* ── tab completion ── */
static const char *rl_specials[] = {"defn", "defmacro", "let", "loop", "recur",
    "lazy-seq", "binding", "when", "cond", "quote", NULL};

static void ed_complete(Ed *e) {
    size_t start = e->pos;
    while (start > 0 && is_sym_char((unsigned char)e->buf[start-1])) start--;
    size_t fraglen = e->pos - start;
    if (!fraglen) { ed_insert_n(e, "  ", 2); return; }   /* nothing to complete: indent */
    const char *matches[64];
    int nm = 0;
    for (Binding *b = gc_root_envs[0]->bindings; b && nm < 64; b = b->next) {
        if (strstr(b->name, "**") || !strncmp(b->name, "clove/", 6)) continue;
        if (!strncmp(b->name, e->buf + start, fraglen)) matches[nm++] = b->name;
    }
    for (int i = 0; rl_specials[i] && nm < 64; i++)
        if (!strncmp(rl_specials[i], e->buf + start, fraglen)) matches[nm++] = rl_specials[i];
    if (nm == 0) return;
    size_t common = strlen(matches[0]);
    for (int i = 1; i < nm; i++) {
        size_t j = 0;
        while (j < common && matches[i][j] == matches[0][j]) j++;
        common = j;
    }
    if (common > fraglen) {
        ed_insert_n(e, matches[0] + fraglen, common - fraglen);
    } else if (nm > 1) {
        size_t keep = e->pos;
        ed_below(e);
        for (int i = 0; i < nm && i < 24; i++)
            printf("%s%s", i ? "  " : "", matches[i]);
        if (nm > 24) printf("  ...(%d total)", nm);
        printf("\r\n");
        e->pos = keep;
    }
}

/* ── history ── */
static void ed_history(Ed *e, int dir) {
    int n = e->hidx + dir;
    if (n < 0 || n > rl_hist_n) return;
    if (e->hidx == rl_hist_n) { free(e->saved); e->saved = strdup(e->buf); }
    e->hidx = n;
    ed_set_text(e, n == rl_hist_n ? (e->saved ? e->saved : "") : rl_hist[n]);
    if (e->vi && e->normal) {      /* vi lands on the first line, like readline */
        e->pos = 0;
    }
}

/* ↑/↓ move between the lines of a multi-line form; past the first/last
 * line they walk history */
static void ed_vertical(Ed *e, int dir) {
    size_t bol = ed_bol(e, e->pos);
    int col = ed_col(e, e->pos);
    if (dir < 0) {
        if (bol == 0) { ed_history(e, -1); return; }
        size_t pbol = ed_bol(e, bol - 1);
        e->pos = ed_at_col(e, pbol, col);
    } else {
        size_t eol = ed_eol(e, e->pos);
        if (eol >= e->len) { ed_history(e, +1); return; }
        e->pos = ed_at_col(e, eol + 1, col);
    }
}

/* ── words ── */
static bool ed_wordc(int c) {   /* vim's lisp 'iskeyword': symbols stay whole */
    return isalnum(c) || c == '_' || (c >= 0x80) || (c && strchr("!$%&*+-/:<=>?'.#", c));
}
static int ed_class(int c, bool big) {
    if (c == 0 || isspace(c)) return 0;
    if (big) return 1;
    return ed_wordc(c) ? 1 : 2;
}
#define EDC(i) ((unsigned char)e->buf[i])
static size_t ed_word_fwd(Ed *e, size_t i, bool big) {   /* w */
    int c0 = ed_class(EDC(i), big);
    while (i < e->len && ed_class(EDC(i), big) == c0 && c0) i++;
    while (i < e->len && isspace(EDC(i))) i++;
    return i;
}
static size_t ed_word_end(Ed *e, size_t i, bool big) {   /* e */
    if (i < e->len) i++;
    while (i < e->len && isspace(EDC(i))) i++;
    int c0 = ed_class(EDC(i), big);
    while (i + 1 < e->len && ed_class(EDC(i + 1), big) == c0) i++;
    return i;
}
static size_t ed_word_back(Ed *e, size_t i, bool big) {  /* b */
    while (i > 0 && isspace(EDC(i - 1))) i--;
    if (i == 0) return 0;
    int c0 = ed_class(EDC(i - 1), big);
    while (i > 0 && ed_class(EDC(i - 1), big) == c0) i--;
    return i;
}

/* ── auto-pairing ── */
static bool ed_in_code(Ed *e) {   /* cursor outside strings and comments */
    EdScan sc; ed_scan(e->buf, e->pos, &sc);
    return !sc.in_str && !sc.in_com;
}
static bool ed_pair_ok_after(Ed *e) {   /* pair only before space, a closer, or the end */
    if (e->pos >= e->len) return true;
    char n = e->buf[e->pos];
    return isspace((unsigned char)n) || strchr(")]}", n);
}
static void ed_type(Ed *e, int c, bool autopair) {
    char ch = (char)c;
    if (autopair && e->pos > 0 && e->buf[e->pos - 1] == '\\' && ed_in_code(e)) autopair = false;
    if (autopair && strchr(")]}", ch) && e->pos < e->len && e->buf[e->pos] == ch && ed_in_code(e)) {
        e->pos++;                                    /* type over the auto-inserted closer */
        return;
    }
    if (autopair && ch == '"') {
        EdScan sc; ed_scan(e->buf, e->pos, &sc);
        if (sc.in_str && e->pos < e->len && e->buf[e->pos] == '"') { e->pos++; return; }
        if (!sc.in_str && !sc.in_com && ed_pair_ok_after(e)) {
            if (ed_insert_n(e, "\"\"", 2)) e->pos--;
            return;
        }
    }
    if (autopair && strchr("([{", ch) && ed_in_code(e) && ed_pair_ok_after(e)) {
        char pair[2] = { ch, ch == '(' ? ')' : ch == '[' ? ']' : '}' };
        if (ed_insert_n(e, pair, 2)) e->pos--;
        return;
    }
    ed_insert_n(e, &ch, 1);
}
static void ed_backspace(Ed *e) {
    if (e->pos == 0) return;
    size_t p = ed_prev(e, e->pos);
    char a = e->buf[p], b = e->pos < e->len ? e->buf[e->pos] : 0;
    if (((a == '(' && b == ')') || (a == '[' && b == ']') || (a == '{' && b == '}') ||
         (a == '"' && b == '"')) && (p == 0 || e->buf[p - 1] != '\\')) {
        ed_delete_range(e, p, e->pos + 1);          /* an empty pair goes together */
        return;
    }
    ed_delete_range(e, p, e->pos);
}

/* newline + indentation for the open brackets before the cursor: two
 * spaces past a `(`, one past a `[` or `{` (Tonsky-style) */
static void ed_newline(Ed *e) {
    EdScan sc; ed_scan(e->buf, e->pos, &sc);
    int ind = 0;
    if (sc.depth > 0 && sc.depth <= 64 && !sc.in_str) {
        long o = sc.open_at[sc.depth - 1];
        ind = ed_col(e, (size_t)o) + (e->buf[o] == '(' ? 2 : 1);
    }
    char sp[128];
    if (ind > 120) ind = 120;
    sp[0] = '\n';
    memset(sp + 1, ' ', (size_t)ind);
    ed_insert_n(e, sp, (size_t)ind + 1);
}

static bool balanced(const char *s);
static bool is_ask_line(const char *s);
static bool ed_complete_input(const char *s) {   /* does Enter submit? */
    return s[0] == '!' || is_ask_line(s) || balanced(s);
}

/* Bracketed paste: insert the bytes as-is (no pairing, no submit on \n). */
static void ed_paste(Ed *e) {
    static const char endseq[] = "\x1b[201~";
    char tail[6]; int m = 0;
    SBuf p = {0};
    for (;;) {
        int c = ed_getbyte();
        if (c < 0) break;
        if (c == endseq[m]) { tail[m++] = (char)c; if (m == 6) break; continue; }
        for (int i = 0; i < m; i++) sb_putc(&p, tail[i]);
        m = 0;
        if (c == endseq[0]) { tail[m++] = (char)c; continue; }
        sb_putc(&p, c == '\r' ? '\n' : (char)c);
    }
    if (p.len) { ed_save_undo(e); ed_insert_n(e, p.data, p.len); }
    free(p.data);
}

/* Ctrl-R incremental reverse search through history. Returns 1 to accept
 * and run, 0 to keep editing (the buffer holds the match). */
static int ed_search(Ed *e) {
    char q[128] = ""; size_t qn = 0;
    int start = rl_hist_n - 1;
    const char *saved_prompt = e->prompt; int saved_pw = e->pw;
    char sp[192];
    for (;;) {
        int match = -1;
        for (int i = start; i >= 0; i--)
            if (strstr(rl_hist[i], q)) { match = i; break; }
        snprintf(sp, sizeof sp, "(reverse-i-search)`%s': ", q);
        e->prompt = sp; e->pw = ed_vis_width(sp);
        if (match >= 0) ed_set_text(e, rl_hist[match]);
        else if (qn) ed_set_text(e, "");
        ed_render(e, false);
        int k = ed_key(e);
        if (k == 18) { if (match > 0) start = match - 1; }
        else if (k == 127 || k == 8) { if (qn) q[--qn] = 0; start = rl_hist_n - 1; }
        else if (k >= 32 && k < 127 && qn < sizeof q - 1) { q[qn++] = (char)k; q[qn] = 0; start = rl_hist_n - 1; }
        else {
            e->prompt = saved_prompt; e->pw = saved_pw;
            if (k == 7 || k == 3) { ed_set_text(e, ""); return 0; }   /* ^G/^C: abort */
            if (k == '\r') return 1;
            if (match >= 0) e->hidx = match;
            return 0;
        }
    }
}

/* ── vi normal mode ── */
static void ed_clamp_normal(Ed *e) {   /* normal mode sits ON a char, not past the line */
    size_t eol = ed_eol(e, e->pos);
    if (e->pos >= eol && e->pos > ed_bol(e, e->pos)) e->pos = ed_prev(e, eol);
}

/* text object [a, b) for i/a + kind; false if none around the cursor */
static bool ed_textobj(Ed *e, bool around, int kind, size_t *a, size_t *b) {
    if (kind == 'w' || kind == 'W') {
        bool big = kind == 'W';
        size_t s = e->pos, t = e->pos;
        if (e->pos >= e->len) return false;
        int c0 = ed_class(EDC(e->pos), big);
        while (s > 0 && ed_class(EDC(s - 1), big) == c0 && EDC(s - 1) != '\n') s--;
        while (t < e->len && ed_class(EDC(t), big) == c0 && EDC(t) != '\n') t++;
        if (around) {
            size_t t2 = t;
            while (t2 < e->len && (EDC(t2) == ' ' || EDC(t2) == '\t')) t2++;
            if (t2 > t) t = t2;
            else while (s > 0 && (EDC(s - 1) == ' ' || EDC(s - 1) == '\t')) s--;
        }
        *a = s; *b = t;
        return true;
    }
    if (kind == '"') {
        EdScan sc; ed_scan(e->buf, e->pos, &sc);
        size_t open;
        if (sc.in_str) {
            open = e->pos;
            while (open > 0) { open--; if (e->buf[open] == '"' && (open == 0 || e->buf[open-1] != '\\')) break; }
        } else if (e->pos < e->len && e->buf[e->pos] == '"') open = e->pos;
        else return false;
        size_t close = open + 1;
        while (close < e->len && !(e->buf[close] == '"' && e->buf[close-1] != '\\')) close++;
        if (close >= e->len) return false;
        *a = around ? open : open + 1; *b = around ? close + 1 : close;
        return true;
    }
    char open = kind == 'b' || kind == '(' || kind == ')' ? '(' :
                kind == '[' || kind == ']' ? '[' :
                kind == 'B' || kind == '{' || kind == '}' ? '{' : 0;
    if (!open) return false;
    /* innermost enclosing `open` bracket containing the cursor */
    EdScan sc;
    size_t upto = e->pos < e->len && e->buf[e->pos] == open ? e->pos + 1 : e->pos;
    ed_scan(e->buf, upto, &sc);
    for (int d = sc.depth - 1; d >= 0 && d < 64; d--) {
        long o = sc.open_at[d];
        if (e->buf[o] != open) continue;
        bool bad;
        long c = rl_match(e->buf, o, &bad);
        if (c < 0) return false;
        *a = around ? (size_t)o : (size_t)o + 1;
        *b = around ? (size_t)c + 1 : (size_t)c;
        return true;
    }
    return false;
}

/* a motion from the cursor: target index, inclusive (e/f/t/$/%), linewise (j/k/G) */
static bool ed_motion(Ed *e, int k, int count, size_t *to, bool *incl, bool *lines) {
    size_t p = e->pos;
    *incl = false; *lines = false;
    for (int n = 0; n < count; n++) {
        switch (k) {
        case 'h': case K_LEFT: case 127: case 8:
            if (p > ed_bol(e, p)) p = ed_prev(e, p);
            break;
        case 'l': case K_RIGHT: case ' ':
            if (p < ed_eol(e, p)) p = ed_next(e, p);
            break;
        case 'w': case 'W': p = ed_word_fwd(e, p, k == 'W'); break;
        case 'b': case 'B': p = ed_word_back(e, p, k == 'B'); break;
        case 'e': case 'E': p = ed_word_end(e, p, k == 'E'); *incl = true; break;
        case '0': case K_HOME: p = ed_bol(e, p); break;
        case '^': p = ed_bol(e, p); while (p < e->len && (EDC(p) == ' ' || EDC(p) == '\t')) p++; break;
        case '$': case K_END: p = ed_eol(e, p); if (p > ed_bol(e, p)) p = ed_prev(e, p); *incl = true; break;
        case 'j': case K_DOWN: { size_t eol = ed_eol(e, p); if (eol >= e->len) return n > 0; p = ed_at_col(e, eol + 1, ed_col(e, p)); *lines = true; break; }
        case 'k': case K_UP: { size_t bol = ed_bol(e, p); if (bol == 0) return n > 0; p = ed_at_col(e, ed_bol(e, bol - 1), ed_col(e, p)); *lines = true; break; }
        case 'G': p = ed_bol(e, e->len); *lines = true; break;
        case '%': {
            size_t s = p;
            while (s < ed_eol(e, p) && !strchr("()[]{}", e->buf[s])) s++;
            if (s >= e->len || !strchr("()[]{}", e->buf[s])) return false;
            bool bad; long m = rl_match(e->buf, (long)s, &bad);
            if (m < 0) return false;
            p = (size_t)m; *incl = true; break;
        }
        case 'f': case 'F': case 't': case 'T': case ';': case ',': {
            static int lastf, lastc;
            int fk = k, fc;
            if (k == ';' || k == ',') {
                if (!lastf) return false;
                fk = lastf; fc = lastc;
                if (k == ',') fk = fk == 'f' ? 'F' : fk == 'F' ? 'f' : fk == 't' ? 'T' : 't';
            } else {
                if (n == 0) { fc = ed_key(e); lastf = k; lastc = fc; } else fc = lastc;
            }
            size_t s = p;
            bool fwd = fk == 'f' || fk == 't';
            if (fwd) {
                size_t eol = ed_eol(e, p);
                s = p + 1 + ((fk == 't' && (k == ';' || k == ',' || n > 0)) ? 1 : 0);
                while (s < eol && EDC(s) != fc) s++;
                if (s >= eol) return false;
                p = fk == 't' ? s - 1 : s;
            } else {
                size_t bol = ed_bol(e, p);
                if (p == bol) return false;
                s = p - 1;
                if (fk == 'T' && (k == ';' || k == ',' || n > 0) && s > bol) s--;
                while (s > bol && EDC(s) != fc) s--;
                if (EDC(s) != fc) return false;
                p = fk == 'T' ? s + 1 : s;
            }
            *incl = fwd;
            break;
        }
        default: return false;
        }
    }
    *to = p;
    return true;
}

static void ed_to_insert(Ed *e) { e->normal = false; e->typing = false; printf("\x1b[6 q"); }
static void ed_to_normal(Ed *e) {
    e->normal = true;
    if (e->pos > ed_bol(e, e->pos)) e->pos = ed_prev(e, e->pos);   /* vim steps back on Esc */
    ed_clamp_normal(e);
    printf("\x1b[2 q");
}

/* range [a, b) of whole lines covering positions a..b (inclusive of b's line) */
static void ed_line_range(Ed *e, size_t a, size_t b, size_t *ra, size_t *rb) {
    if (a > b) { size_t t = a; a = b; b = t; }
    *ra = ed_bol(e, a);
    size_t eol = ed_eol(e, b);
    *rb = eol < e->len ? eol + 1 : eol;
    if (eol >= e->len && *ra > 0) *ra = *ra - 1;   /* last line: take the newline before it */
}

/* Operator d/c/y over [a, b). Returns true when it leaves normal mode. */
static bool ed_apply_op(Ed *e, int op, size_t a, size_t b, bool lines) {
    if (a > b) { size_t t = a; a = b; b = t; }
    if (lines) {
        size_t ra, rb; ed_line_range(e, a, b, &ra, &rb);
        /* yank as complete lines (without the joining newline position quirks) */
        size_t ya = ed_bol(e, a), yb = ed_eol(e, b);
        if (a > b) { ya = ed_bol(e, b); yb = ed_eol(e, a); }
        ed_set_yank(e->buf + ya, yb - ya, true);
        if (op == 'y') { e->pos = ya; return false; }
        ed_save_undo(e);
        if (op == 'c') {
            ed_delete_range(e, ya, yb);
            e->pos = ya;
            ed_to_insert(e);
            return true;
        }
        ed_delete_range(e, ra, rb);
        e->pos = ra < e->len ? ra : ed_bol(e, e->len);
        if (e->pos < e->len && e->buf[e->pos] == '\n' && ra > 0) e->pos = ed_bol(e, ra);
        return false;
    }
    ed_set_yank(e->buf + a, b - a, false);
    if (op == 'y') { e->pos = a; return false; }
    ed_save_undo(e);
    ed_delete_range(e, a, b);
    e->pos = a;
    if (op == 'c') { ed_to_insert(e); return true; }
    return false;
}

static void ed_put(Ed *e, bool after, int count) {
    if (!ed_yank) return;
    ed_save_undo(e);
    for (int n = 0; n < count; n++) {
        if (ed_yank_lines) {
            if (after) {
                e->pos = ed_eol(e, e->pos);
                ed_insert_n(e, "\n", 1);
                size_t at = e->pos;
                ed_insert_n(e, ed_yank, strlen(ed_yank));
                e->pos = at;
            } else {
                e->pos = ed_bol(e, e->pos);
                size_t at = e->pos;
                ed_insert_n(e, ed_yank, strlen(ed_yank));
                ed_insert_n(e, "\n", 1);
                e->pos = at;
            }
        } else {
            if (after && e->pos < e->len && e->buf[e->pos] != '\n') e->pos = ed_next(e, e->pos);
            ed_insert_n(e, ed_yank, strlen(ed_yank));
            if (e->pos > 0) e->pos = ed_prev(e, e->pos);
        }
    }
}

/* One normal-mode command. Returns 1 accept line, -1 EOF, 0 continue. */
static int ed_normal_cmd(Ed *e, int k) {
    int count = 0;
    while ((k >= '1' && k <= '9') || (count && k == '0')) { count = count * 10 + (k - '0'); k = ed_key(e); }
    int cnt = count ? count : 1;
    size_t to; bool incl, lines;
    switch (k) {
    case 'i': ed_save_undo(e); ed_to_insert(e); return 0;
    case 'a': ed_save_undo(e); if (e->pos < ed_eol(e, e->pos)) e->pos = ed_next(e, e->pos); ed_to_insert(e); return 0;
    case 'I': ed_save_undo(e); e->pos = ed_bol(e, e->pos); while (e->pos < e->len && (EDC(e->pos) == ' ')) e->pos++; ed_to_insert(e); return 0;
    case 'A': ed_save_undo(e); e->pos = ed_eol(e, e->pos); ed_to_insert(e); return 0;
    case 'o': ed_save_undo(e); e->pos = ed_eol(e, e->pos); ed_newline(e); ed_to_insert(e); return 0;
    case 'O': {
        ed_save_undo(e);
        size_t bol = ed_bol(e, e->pos);
        int ind = 0; for (size_t j = bol; j < e->len && e->buf[j] == ' '; j++) ind++;
        e->pos = bol;
        char sp[128]; if (ind > 120) ind = 120; memset(sp, ' ', (size_t)ind); sp[ind] = '\n';
        ed_insert_n(e, sp, (size_t)ind + 1);
        e->pos = bol + (size_t)ind;
        ed_to_insert(e);
        return 0;
    }
    case 'x': case K_DEL: {
        size_t eol = ed_eol(e, e->pos), b = e->pos;
        for (int n = 0; n < cnt && b < eol; n++) b = ed_next(e, b);
        if (b > e->pos) { ed_set_yank(e->buf + e->pos, b - e->pos, false); ed_save_undo(e); ed_delete_range(e, e->pos, b); }
        ed_clamp_normal(e); return 0;
    }
    case 'X': {
        size_t bol = ed_bol(e, e->pos), a = e->pos;
        for (int n = 0; n < cnt && a > bol; n++) a = ed_prev(e, a);
        if (a < e->pos) { ed_set_yank(e->buf + a, e->pos - a, false); ed_save_undo(e); ed_delete_range(e, a, e->pos); }
        return 0;
    }
    case 's': { size_t b = e->pos; for (int n = 0; n < cnt && b < ed_eol(e, e->pos); n++) b = ed_next(e, b); ed_apply_op(e, 'c', e->pos, b, false); return 0; }
    case 'S': ed_apply_op(e, 'c', e->pos, e->pos, true); return 0;
    case 'D': { size_t eol = ed_eol(e, e->pos); ed_apply_op(e, 'd', e->pos, eol, false); ed_clamp_normal(e); return 0; }
    case 'C': ed_apply_op(e, 'c', e->pos, ed_eol(e, e->pos), false); return 0;
    case 'Y': ed_apply_op(e, 'y', e->pos, e->pos, true); return 0;
    case 'p': ed_put(e, true, cnt); return 0;
    case 'P': ed_put(e, false, cnt); return 0;
    case 'u': for (int n = 0; n < cnt; n++) ed_undo(e); ed_clamp_normal(e); return 0;
    case 18: for (int n = 0; n < cnt; n++) ed_redo(e); ed_clamp_normal(e); return 0;   /* ^R */
    case 'r': {
        int c = ed_key(e);
        if (c < 32 || c > 126) return 0;
        size_t eol = ed_eol(e, e->pos);
        if (e->pos + (size_t)cnt > eol) return 0;
        ed_save_undo(e);
        for (int n = 0; n < cnt; n++) e->buf[e->pos + (size_t)n] = (char)c;
        e->pos += (size_t)cnt - 1;
        return 0;
    }
    case '~': {
        ed_save_undo(e);
        for (int n = 0; n < cnt && e->pos < ed_eol(e, e->pos); n++) {
            char c = e->buf[e->pos];
            e->buf[e->pos] = isupper((unsigned char)c) ? (char)tolower((unsigned char)c) : (char)toupper((unsigned char)c);
            e->pos = ed_next(e, e->pos);
        }
        ed_clamp_normal(e); return 0;
    }
    case 'J': {
        ed_save_undo(e);
        for (int n = 0; n < (cnt > 1 ? cnt - 1 : 1); n++) {
            size_t eol = ed_eol(e, e->pos);
            if (eol >= e->len) break;
            size_t nb = eol + 1;
            while (nb < e->len && e->buf[nb] == ' ') nb++;
            ed_delete_range(e, eol, nb);
            e->pos = eol;
            if (eol > 0 && e->buf[eol - 1] != ' ' && e->pos < e->len && !strchr(")]}", e->buf[e->pos]))
                ed_insert_n(e, " ", 1), e->pos = eol;
        }
        return 0;
    }
    case 'g': {
        int k2 = ed_key(e);
        if (k2 == 'g') e->pos = 0;
        return 0;
    }
    case 'v': return 0;                       /* visual mode: not supported */
    case '.': {
        int n = ed_nlast;
        if (!n) return 0;
        for (int i = 0; i < n && ed_qt < 512; i++) ed_q[ed_qt++] = ed_last[i];
        return 0;
    }
    case 'd': case 'c': case 'y': {
        int op = k;
        int k2 = ed_key(e), count2 = 0;
        while ((k2 >= '1' && k2 <= '9') || (count2 && k2 == '0')) { count2 = count2 * 10 + (k2 - '0'); k2 = ed_key(e); }
        int c2 = cnt * (count2 ? count2 : 1);
        if (k2 == op) {                           /* dd cc yy: whole lines */
            size_t b = e->pos;
            for (int n = 1; n < c2; n++) { size_t eol = ed_eol(e, b); if (eol >= e->len) break; b = eol + 1; }
            ed_apply_op(e, op, e->pos, b, true);
            if (op != 'c') ed_clamp_normal(e);
            return 0;
        }
        if (k2 == 'i' || k2 == 'a') {            /* text objects */
            int kind = ed_key(e);
            size_t a, b;
            if (ed_textobj(e, k2 == 'a', kind, &a, &b)) ed_apply_op(e, op, a, b, false);
            if (op != 'c' || e->normal) ed_clamp_normal(e);
            return 0;
        }
        if (op == 'c' && (k2 == 'w' || k2 == 'W')) { /* cw acts like ce (vim) */
            if (e->pos < e->len && !isspace(EDC(e->pos))) {
                size_t p = e->pos;
                for (int n = 0; n < c2; n++) p = ed_word_end(e, n ? p : (p > 0 ? p - 1 : p), k2 == 'W');
                /* ed_word_end from the char before keeps a 1-char word */
                size_t b = p < e->len ? ed_next(e, p) : p;
                ed_apply_op(e, 'c', e->pos, b, false);
                return 0;
            }
        }
        if (k2 == 'g') { int k3 = ed_key(e); if (k3 != 'g') return 0; ed_apply_op(e, op, 0, e->pos, true); return 0; }
        if (!ed_motion(e, k2, c2, &to, &incl, &lines)) return 0;
        size_t a = e->pos, b = to;
        if (b < a) { size_t t = a; a = b; b = t; incl = incl && to != e->pos; }
        if (incl && b < e->len) b = ed_next(e, b);
        /* dw on the last word of a line stops at the line end (vim) */
        if ((k2 == 'w' || k2 == 'W') && !lines) { size_t eol = ed_eol(e, a); if (b > eol) b = eol; }
        ed_apply_op(e, op, a, b, lines);
        if (op != 'c' || e->normal) ed_clamp_normal(e);
        return 0;
    }
    case 'j': case 'k': case K_UP: case K_DOWN: {
        bool up = k == 'k' || k == K_UP;
        for (int n = 0; n < cnt; n++) {
            size_t bol = ed_bol(e, e->pos), eol = ed_eol(e, e->pos);
            if (up && bol == 0) { ed_history(e, -1); break; }
            if (!up && eol >= e->len) { ed_history(e, +1); break; }
            ed_vertical(e, up ? -1 : 1);
        }
        ed_clamp_normal(e);
        return 0;
    }
    default:
        if (ed_motion(e, k, cnt, &to, &incl, &lines)) { e->pos = to; ed_clamp_normal(e); }
        return 0;
    }
}

/* Is k a normal-mode key that starts a change (recorded for `.`)? */
static bool ed_is_change(int k) {
    return k && k < 256 && strchr("dcxXsSrDCpPoOiaIAJ~", k);
}

/* Edit one line; `init` (may be NULL) is preloaded with the cursor at its
 * end, so a proposed line can be accepted with Enter or edited first. */
static bool rl_edit_init(const char *prompt, char *buf, size_t bufcap, const char *init) {
    RlTermState st;
    gc_idle_fd(0);
    if (!rl_raw_enter(&st)) {   /* not a capable console: plain line input */
        fputs(prompt, stdout);
        if (init) fputs(init, stdout);
        fflush(stdout);
        if (!fgets(buf, (int)bufcap, stdin)) return false;
        buf[strcspn(buf, "\n")] = 0;
        return true;
    }
    Ed ed = {0}, *e = &ed;
    e->buf = buf; e->cap = bufcap; buf[0] = 0;
    e->prompt = prompt; e->pw = ed_vis_width(prompt);
    e->vi = ed_vi_mode();
    e->hidx = rl_hist_n;
    if (init) ed_set_text(e, init);
    ed_qh = ed_qt = 0;
    printf("\x1b[?2004h");                           /* bracketed paste on */
    if (e->vi) printf("\x1b[6 q");                   /* insert mode: bar cursor */
    ed_render(e, false);
    int result = 0;                                  /* 1 accept, -1 EOF */
    while (!result) {
        int k = ed_key(e);
        if (k < 0) { result = -1; break; }
        if (k == K_NONE) continue;
        if (k == K_PASTE) { ed_paste(e); ed_render(e, false); continue; }
        if (e->vi && e->normal) {
            if (k == '\r' || k == '\n') {
                if (ed_complete_input(e->buf)) { result = 1; break; }
                e->pos = ed_eol(e, e->pos); ed_save_undo(e); ed_newline(e); ed_to_insert(e);
            } else if (k == 4 && e->len == 0) { result = -1; break; }
            else if (k == 3) { ed_save_undo(e); ed_set_text(e, ""); ed_to_insert(e); }
            else if (k == 12) printf("\x1b[2J\x1b[H"), e->prev_crow = 0;
            else if (k == K_ESC) { /* nothing pending */ }
            else {
                bool change = ed_is_change(k) || (k >= '1' && k <= '9');
                if (change) { ed_recording = true; ed_nrec = 0; ed_rec[ed_nrec++] = k; }
                int r = ed_normal_cmd(e, k);
                if (change && e->normal) {               /* finished inside normal mode */
                    ed_recording = false;
                    if (ed_nrec > 0 && ed_is_change(ed_rec[0] >= '1' && ed_rec[0] <= '9' ? ed_rec[ed_nrec - 1] : ed_rec[0])) {
                        memcpy(ed_last, ed_rec, sizeof(int) * (size_t)ed_nrec); ed_nlast = ed_nrec;
                    }
                }
                if (r) { result = r; break; }
            }
            ed_render(e, false);
            continue;
        }
        /* insert mode (vi) or emacs */
        if (k == K_ESC) {
            if (e->vi) {
                ed_to_normal(e);
                if (ed_recording) {                      /* a change that went through insert */
                    ed_recording = false;
                    memcpy(ed_last, ed_rec, sizeof(int) * (size_t)ed_nrec); ed_nlast = ed_nrec;
                }
            }
            ed_render(e, false);
            continue;
        }
        bool was_typing = e->typing;
        e->typing = false;
        switch (k) {
        case '\r':
            if (ed_complete_input(e->buf)) { result = 1; break; }
            ed_save_undo(e); ed_newline(e); break;
        case '\n': case K_ALT_ENTER: ed_save_undo(e); ed_newline(e); break;
        case 4:                                          /* ^D */
            if (e->len == 0) { result = -1; break; }
            if (e->pos < e->len) { ed_save_undo(e); ed_delete_range(e, e->pos, ed_next(e, e->pos)); }
            break;
        case 3: ed_save_undo(e); ed_set_text(e, ""); break;          /* ^C: clear */
        case 127: case 8: if (!was_typing) ed_save_undo(e); ed_backspace(e); e->typing = true; break;
        case K_DEL: if (e->pos < e->len) { ed_save_undo(e); ed_delete_range(e, e->pos, ed_next(e, e->pos)); } break;
        case 1: case K_HOME: e->pos = ed_bol(e, e->pos); break;         /* ^A */
        case 5: case K_END: e->pos = ed_eol(e, e->pos); break;          /* ^E */
        case 2: case K_LEFT: e->pos = ed_prev(e, e->pos); break;        /* ^B */
        case 6: case K_RIGHT: e->pos = ed_next(e, e->pos); break;       /* ^F */
        case 11: {                                                      /* ^K */
            size_t eol = ed_eol(e, e->pos);
            if (eol == e->pos && eol < e->len) eol++;                   /* at line end: join */
            ed_set_yank(e->buf + e->pos, eol - e->pos, false);
            ed_save_undo(e); ed_delete_range(e, e->pos, eol); break;
        }
        case 21: {                                                      /* ^U */
            size_t bol = ed_bol(e, e->pos);
            ed_set_yank(e->buf + bol, e->pos - bol, false);
            ed_save_undo(e); ed_delete_range(e, bol, e->pos); break;
        }
        case 23: case K_ALT_BS: {                                        /* ^W */
            size_t a = ed_word_back(e, e->pos, k == 23);
            ed_set_yank(e->buf + a, e->pos - a, false);
            ed_save_undo(e); ed_delete_range(e, a, e->pos); break;
        }
        case K_ALT_D: {
            size_t b = e->pos;
            while (b < e->len && !ed_wordc(EDC(b))) b++;
            while (b < e->len && ed_wordc(EDC(b))) b++;
            ed_set_yank(e->buf + e->pos, b - e->pos, false);
            ed_save_undo(e); ed_delete_range(e, e->pos, b); break;
        }
        case 25: if (ed_yank) { ed_save_undo(e); ed_insert_n(e, ed_yank, strlen(ed_yank)); } break;   /* ^Y */
        case 31: ed_undo(e); break;                                     /* ^_ */
        case K_ALT_B: case K_CLEFT: e->pos = ed_word_back(e, e->pos, false); break;
        case K_ALT_F: case K_CRIGHT: {
            size_t b = e->pos;
            while (b < e->len && !ed_wordc(EDC(b))) b++;
            while (b < e->len && ed_wordc(EDC(b))) b++;
            e->pos = b; break;
        }
        case 12: printf("\x1b[2J\x1b[H"); e->prev_crow = 0; break;     /* ^L */
        case 16: case K_UP: ed_vertical(e, -1); break;                  /* ^P */
        case 14: case K_DOWN: ed_vertical(e, +1); break;                /* ^N */
        case K_PGUP: ed_history(e, -(e->hidx)); break;
        case K_PGDN: ed_history(e, rl_hist_n - e->hidx); break;
        case 18: if (ed_search(e)) result = 1; break;                   /* ^R */
        case '\t': ed_save_undo(e); ed_complete(e); break;
        default:
            if ((k >= 32 && k < 127) || (k >= 0x80 && k < 0x100)) {
                if (!was_typing) ed_save_undo(e);
                ed_type(e, k, k < 0x80);
                e->typing = true;
            }
        }
        if (result) break;
        ed_render(e, false);
    }
    if (result == 1) ed_render(e, true);
    else { e->pos = e->len; ed_render(e, true); }
    printf("\x1b[?2004l");
    if (e->vi) printf("\x1b[0 q");                   /* the terminal's own cursor again */
    fflush(stdout);
    rl_raw_exit(&st);
    ed_recording = false;
    while (e->nundo) free(e->undo[--e->nundo].text);
    while (e->nredo) free(e->redo[--e->nredo].text);
    free(e->saved);
    return result == 1;
}

static bool rl_edit(const char *prompt, char *buf, size_t bufcap) {
    return rl_edit_init(prompt, buf, bufcap, NULL);
}

static bool balanced(const char *s) {
    int depth = 0;
    bool in_str = false, in_com = false;
    for (const char *c = s; *c; c++) {
        if (in_com) { if (*c == '\n') in_com = false; continue; }
        if (in_str) {
            if (*c == '\\' && c[1]) c++;
            else if (*c == '"') in_str = false;
            continue;
        }
        if (*c == '\\') { if (c[1]) c++; continue; }   /* char literal: \( */
        if (*c == '"') in_str = true;
        else if (*c == ';') in_com = true;
        else if (strchr("([{", *c)) depth++;
        else if (strchr(")]}", *c)) depth--;
    }
    return depth <= 0 && !in_str;
}

/* Open-paren depth of a pending REPL form (same scan as balanced) — the
 * continuation prompt indents two spaces per level so multi-line entry
 * reads like an editor would lay it out. */
static int open_depth(const char *s) {
    int depth = 0;
    bool in_str = false, in_com = false;
    for (const char *c = s; *c; c++) {
        if (in_com) { if (*c == '\n') in_com = false; continue; }
        if (in_str) {
            if (*c == '\\' && c[1]) c++;
            else if (*c == '"') in_str = false;
            continue;
        }
        if (*c == '\\') { if (c[1]) c++; continue; }   /* char literal: \( */
        if (*c == '"') in_str = true;
        else if (*c == ';') in_com = true;
        else if (strchr("([{", *c)) depth++;
        else if (strchr(")]}", *c)) depth--;
    }
    return depth < 0 ? 0 : depth;
}

/* Record a result in the absolute history: *results* grows by one and
 * (*results* n) retrieves by prompt number because vectors are callable.
 * Index 0 is a nil spacer so numbers match the prompt. (*out* was
 * deliberately avoided — Clojure reserves it for the stdout stream.) */
static void repl_record(CloveEnv *env, Clove *result) {
    Clove *outv = env_lookup_maybe(env, "*results*");
    if (!outv || outv->tag != CLOVE_VECTOR) {
        outv = mk_empty_vec();
        outv = vec_conj1(outv, NIL);
    }
    outv = vec_conj1(outv, result);
    env_define_root(env_root(env), intern("*results*", 9), outv);
    Clove *star2 = env_lookup_maybe(env, "*1");
    Clove *star3 = env_lookup_maybe(env, "*2");
    if (star3) env_define_root(env_root(env), intern("*3", 2), star3);
    if (star2) env_define_root(env_root(env), intern("*2", 2), star2);
    env_define_root(env_root(env), intern("*1", 2), result);
}

/* The session transcript `? question` hands to Claude: inputs, rendered
 * results, errors and earlier answers, as the user saw them. Plain malloc
 * memory (never a Clove value), capped by dropping the oldest whole lines. */
#define REPL_LOG_MAX (32 * 1024)
static SBuf repl_log;
static void repl_log_add(const char *pfx, const char *s, size_t n) {
    sb_puts(&repl_log, pfx);
    sb_grow(&repl_log, n + 1);
    memcpy(repl_log.data + repl_log.len, s, n);
    repl_log.len += n;
    repl_log.data[repl_log.len] = '\0';
    if (n == 0 || s[n-1] != '\n') sb_putc(&repl_log, '\n');
    if (repl_log.len > REPL_LOG_MAX) {
        const char *cut = strchr(repl_log.data + repl_log.len - REPL_LOG_MAX, '\n');
        size_t drop = cut ? (size_t)(cut + 1 - repl_log.data) : repl_log.len;
        memmove(repl_log.data, repl_log.data + drop, repl_log.len - drop + 1);
        repl_log.len -= drop;
    }
}

/* (clove/repl-edit* prompt init) → the line as edited (Enter accepts), or
 * nil when it comes back empty (^C clears) or on EOF. A non-empty line also
 * joins the ↑ history. Used by claude.clj to propose a form for the user to
 * run. */
static Clove *prim_repl_edit(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs != 2) clove_error("clove/repl-edit*: expected prompt and initial text");
    const char *prompt = as_str(argv[0], "clove/repl-edit*");
    const char *init = argv[1] == NIL ? NULL : as_str(argv[1], "clove/repl-edit*");
    static char line[RL_MAX];
    fflush(stdout);
    if (!rl_edit_init(prompt, line, sizeof line, init)) return NIL;
    const char *t = line;
    while (*t == ' ') t++;
    if (!*t) return NIL;
    hist_add(line);
    return mk_str(line, strlen(line));
}

/* (clove/edit-mode) → :vi or :emacs, the REPL's key bindings;
 * (clove/edit-mode :vi) switches from the next prompt on. */
static Clove *prim_edit_mode(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs > 1) clove_error("clove/edit-mode: expected :vi, :emacs, or nothing");
    if (nargs == 1) {
        const char *m = argv[0]->tag == CLOVE_KEYWORD ? argv[0]->as.kw :
                        argv[0]->tag == CLOVE_STRING ? argv[0]->as.str : "";
        if (!strcmp(m, "vi") || !strcmp(m, "vim")) ed_mode_cfg = 1;
        else if (!strcmp(m, "emacs")) ed_mode_cfg = 0;
        else clove_error("clove/edit-mode: expected :vi or :emacs");
    }
    return mk_kw(ed_vi_mode() ? intern("vi", 2) : intern("emacs", 5));
}

/* (clove/repl-log* s) → nil; append s to the transcript `? ` sends along. */
static Clove *prim_repl_log(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs != 1) clove_error("clove/repl-log*: expected a string");
    const char *s = as_str(argv[0], "clove/repl-log*");
    repl_log_add("", s, strlen(s));
    return NIL;
}

/* `? question`: answer via claude.clj's claude/ask (loaded on first use),
 * passing the transcript. Errors (no key, curl failure) longjmp to the
 * REPL's handler like any eval error. */
static Clove *repl_ask_claude(CloveEnv *env, const char *q) {
    Binding *b = root_find(env_root(env), intern("claude/ask", 10), NULL, false);
    if (!b || b->value == NIL) {
        const char *src = "(require '[claude])";
        eval(env, read_form(&src));
        b = root_find(env_root(env), intern("claude/ask", 10), NULL, false);
        if (!b || b->value == NIL) clove_error("claude.clj did not define claude/ask");
    }
    Clove *argv[2] = { mk_str(q, strlen(q)),
                      mk_str(repl_log.data ? repl_log.data : "", repl_log.len) };
    return apply(env_root(env), b->value, argv, 2);
}

/* `? ...` is prose for Claude, not code — but `?x` stays a symbol (logic vars) */
static bool repl_last_error;   /* did the previous entry end in an error? */
static bool is_ask_line(const char *s) { return s[0] == '?' && (s[1] == ' ' || s[1] == 0); }

static int run_repl(CloveEnv *env) {
    clove_interactive = true;
    ed_env = env;
    hist_load();
#ifdef _WIN32
    SetConsoleCtrlHandler(clove_ctrl_handler, 1);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = clove_on_sigint;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, NULL);
#endif
    printf("clove %s — tab completes, (doc x) (source x) (dir ns) (dbg x), ↑/^R history, *1 *2 *3 / (*results* n) hold results, !cmd shells out, ? question asks Claude\n",
           CLOVE_VERSION);
    /* static, not stack: the conservative GC scans the whole C stack */
    static char form[RL_MAX * 4];
    static char line[RL_MAX];
    int out_n = 1;
    char prompt[48];
    for (;;) {
        form[0] = 0;
        snprintf(prompt, sizeof prompt, "clove[%d]> ", out_n);
        if (!rl_edit(prompt, line, sizeof line)) break;
        snprintf(form, sizeof form, "%s", line);
        while (form[0] != '!' && !is_ask_line(form) && !balanced(form)) {
            char cprompt[64];
            int ind = open_depth(form) * 2;
            if (ind > 40) ind = 40;
            snprintf(cprompt, sizeof cprompt, "    ...> %*s", ind, "");
            if (!rl_edit(cprompt, line, sizeof line)) break;
            size_t fl = strlen(form);
            snprintf(form + fl, sizeof form - fl, "\n%s", line);
        }
        if (!form[0]) continue;
        hist_add(form);
        if (setjmp(err_jmp) != 0) {
            /* *e / (pst): keep the exception around for the post-mortem */
            Clove *exc = err_as_value();
            env_define_root(env_root(env), intern("*e", 2), exc);
            {
                SBuf eb = {0};
                print_to(&eb, exc, true);
                repl_log_add("!! ", eb.data ? eb.data : "", eb.len);
                free(eb.data);
            }
            print_error();
            repl_last_error = true;
            {   /* point at `?` only when it can work: a terminal and a key */
                const char *k = getenv("ANTHROPIC_API_KEY");
                if (k && *k && isatty(1)) printf("\x1b[2m(? explains)\x1b[0m\n");
            }
            vsp = 0;
            eval_sp = 0;
            vm_tsp = 0;
            continue;
        }
        /* the entered form is the error-excerpt source for this input */
        err_src_text = form;
        err_src_name = "<repl>";
        rd_line = 1;
        rd_line_start = form;
        rd_file_cell = NULL;   /* typed forms have no :file (a stale one would mislabel) */
        {   /* log the input, numbered like the prompt it was typed at */
            char pfx[32];
            snprintf(pfx, sizeof pfx, "clove[%d]> ", out_n);
            repl_log_add(pfx, form, strlen(form));
        }
        if (is_ask_line(form)) {               /* ask mode: ? why did [3] fail */
            const char *q = form + 1;
            while (*q == ' ') q++;
            if (!*q && repl_last_error) /* bare ? right after an error: explain it */
                q = "Explain the error at the end of the transcript: what went wrong "
                    "and how to fix it.";
            if (!*q) {
                printf("? <question> asks Claude, with this session's transcript as context "
                       "(needs curl + ANTHROPIC_API_KEY; see claude.clj). "
                       "A bare ? right after an error explains it.\n");
                continue;
            }
            Clove *ans = repl_ask_claude(env, q);
            if (ans->tag == CLOVE_STRING)   /* already streamed to the terminal */
                repl_log_add("claude: ", ans->as.str, strlen(ans->as.str));
            repl_record(env, ans);   /* *1 is the answer */
            out_n++;
            continue;
        }
        repl_last_error = false;           /* this entry succeeds unless it longjmps */
        if (form[0] == '!') {                  /* shell mode: !ls -la */
            const char *cmd = form + 1;
            while (*cmd == ' ') cmd++;
            if (!*cmd) continue;
            Clove *carg[1] = {mk_str(cmd, strlen(cmd))};
            Clove *r = prim_sh(env, carg, 1);   /* {:exit n :out s} */
            Clove *out, *exitc;
            if (map_find(r, mk_kw(intern("out", 3)), &out) && out->tag == CLOVE_STRING) {
                fputs(out->as.str, stdout);
                repl_log_add("", out->as.str, strlen(out->as.str));
            }
            if (map_find(r, mk_kw(intern("exit", 4)), &exitc) &&
                exitc->tag == CLOVE_INT && exitc->as.i != 0)
                printf("\x1b[31m[exit %lld]\x1b[0m\n", (long long)exitc->as.i);
            repl_record(env, r);   /* shell results are numbered too */
            out_n++;
            continue;
        }
        const char *p = form;
        g_interrupt = 0;    /* a ^C typed at the prompt must not kill this eval */
        while (*p) {
            skip_ws(&p);
            if (!*p) break;
            Clove *f = read_form(&p);
            if (!f) break;
            Clove *result = eval(env, f);
            repl_record(env, result);
            printf("\x1b[2m[%d]\x1b[0m ", out_n);
            {   /* wide results pretty-print instead of wrapping mid-token;
                 * *print-length* defaults to 100 for THIS print only, so an
                 * infinite seq shows (0 1 ... 99 ...) instead of hanging */
                Binding *plb = root_find(env_root(env), intern("*print-length*", 14), NULL, false);
                Clove *saved_pl = plb ? plb->value : NULL;
                bool guard = plb && (saved_pl == NULL || saved_pl == NIL);
                if (guard) plb->value = mk_int(100);
                SBuf sb = {0};
                int tw = term_width();
                print_to(&sb, result, true);
                if ((int)sb.len > tw - 8) { sb.len = 0; pp_to(&sb, result, 0, tw - 8, 0); }
                if (guard) plb->value = saved_pl;
                if (sb.data) fwrite(sb.data, 1, sb.len, stdout);
                {
                    char pfx[32];
                    snprintf(pfx, sizeof pfx, "[%d] ", out_n);
                    repl_log_add(pfx, sb.data ? sb.data : "", sb.len);
                }
                free(sb.data);
            }
            putchar('\n');
            out_n++;
        }
        rd_line = 0;
    }
    return 0;
}

/* ───── nREPL server ─────────────────────────────────────────────────── */

/* Minimal nREPL-over-bencode so editors (Conjure, CIDER, Calva) can talk
 * to clove: ./clove --nrepl [port]. Single client at a time, blocking IO.
 * Ops: clone, describe, eval, load-file, close, ls-sessions, interrupt. */

#ifndef _WIN32   /* the server loop relies on fdopen() over a socket fd */
#include <sys/socket.h>
#include <netinet/in.h>

/* ── bencode writing ── */
static void bw_str(FILE *f, const char *s, size_t n) { fprintf(f, "%zu:", n); fwrite(s, 1, n, f); }
static void bw_cstr(FILE *f, const char *s) { bw_str(f, s, strlen(s)); }
static void bw_kv(FILE *f, const char *k, const char *v) { bw_cstr(f, k); bw_cstr(f, v); }

/* ── bencode reading: pull out the string fields we care about ── */
typedef struct { char *op, *code, *id, *session, *file, *prefix, *sym; } NreplMsg;

#define NREPL_MAX_STR ((size_t)64 << 20)   /* one string field, 64 MB */

/* A length prefix that isn't all digits or exceeds the cap ends the session. */
static char *br_string(FILE *f, int first) {
    size_t n = (size_t)(first - '0');
    int c;
    while ((c = fgetc(f)) != ':') {
        if (c < '0' || c > '9') return NULL;
        n = n * 10 + (size_t)(c - '0');
        if (n > NREPL_MAX_STR) return NULL;
    }
    char *s = malloc(n + 1);
    if (!s || fread(s, 1, n, f) != n) { free(s); return NULL; }
    s[n] = '\0';
    return s;
}

static bool br_skip(FILE *f, int c);  /* skip any bencode value */

static bool br_skip_body(FILE *f) {  /* skip until matching 'e' (list/dict) */
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) return false;
        if (c == 'e') return true;
        if (!br_skip(f, c)) return false;
    }
}

static bool br_skip(FILE *f, int c) {
    if (c == 'i') { while ((c = fgetc(f)) != 'e') if (c == EOF) return false; return true; }
    if (c == 'l' || c == 'd') return br_skip_body(f);
    if (c >= '0' && c <= '9') { char *s = br_string(f, c); bool ok = s != NULL; free(s); return ok; }
    return false;
}

/* Read one top-level dict message; returns false on EOF/garbage. */
static bool nrepl_read(FILE *f, NreplMsg *m) {
    memset(m, 0, sizeof *m);
    gc_idle_fd(fileno(f));
    int c = fgetc(f);
    if (c != 'd') return false;
    for (;;) {
        c = fgetc(f);
        if (c == 'e') return true;
        if (c < '0' || c > '9') return false;
        char *key = br_string(f, c);
        if (!key) return false;
        c = fgetc(f);
        if (c >= '0' && c <= '9') {
            char *val = br_string(f, c);
            if (!val) { free(key); return false; }
            if      (!strcmp(key, "op"))      m->op = val;
            else if (!strcmp(key, "code"))    m->code = val;
            else if (!strcmp(key, "id"))      m->id = val;
            else if (!strcmp(key, "session")) m->session = val;
            else if (!strcmp(key, "file"))    m->file = val;
            else if (!strcmp(key, "prefix"))  m->prefix = val;
            else if (!strcmp(key, "sym"))     m->sym = val;
            else if (!strcmp(key, "symbol") && !m->sym) m->sym = val;  /* older clients */
            else free(val);
        } else if (!br_skip(f, c)) { free(key); return false; }
        free(key);
    }
}

static void nrepl_free(NreplMsg *m) {
    free(m->op); free(m->code); free(m->id); free(m->session); free(m->file);
    free(m->prefix); free(m->sym);
}

/* ── responses: every reply echoes id + session ── */
static void resp_head(FILE *f, NreplMsg *m) {
    fputc('d', f);
    if (m->id) bw_kv(f, "id", m->id);
    bw_kv(f, "session", m->session ? m->session : "none");
}

static void resp_status(FILE *f, NreplMsg *m, const char *status) {
    resp_head(f, m);
    bw_cstr(f, "status");
    fputc('l', f); bw_cstr(f, status); fputc('e', f);
    fputc('e', f);
    fflush(f);
}

static void resp_status2(FILE *f, NreplMsg *m, const char *s1, const char *s2) {
    resp_head(f, m);
    bw_cstr(f, "status");
    fputc('l', f); bw_cstr(f, s1); bw_cstr(f, s2); fputc('e', f);
    fputc('e', f);
    fflush(f);
}

static void resp_field(FILE *f, NreplMsg *m, const char *key, const char *val, size_t n) {
    resp_head(f, m);
    bw_cstr(f, key); bw_str(f, val, n);
    fputc('e', f);
    fflush(f);
}

/* nREPL 0.8 "completions" (and cider-style "complete"): candidates from the
 * flat root bindings — a qualified prefix like "str/jo" matches naturally. */
static void nrepl_completions(FILE *out, NreplMsg *m, CloveEnv *env, const char *prefix) {
    resp_head(out, m);
    bw_cstr(out, "completions");
    fputc('l', out);
    size_t plen = strlen(prefix);
    int shown = 0;
    for (Binding *b = env_root(env)->bindings; b && shown < 200; b = b->next) {
        if (strncmp(b->name, prefix, plen)) continue;
        if (strstr(b->name, "**") || !strncmp(b->name, "clove/", 6)) continue;
        Clove *v = b->value;
        const char *ty = "var";
        if (v != NIL && v->tag == CLOVE_FN) ty = v->as.fn.is_macro ? "macro" : "function";
        else if (v != NIL && v->tag == CLOVE_NATIVE) ty = "function";
        fputc('d', out);
        bw_kv(out, "candidate", b->name);
        bw_kv(out, "type", ty);
        fputc('e', out);
        shown++;
    }
    fputc('e', out);
    bw_cstr(out, "status");
    fputc('l', out); bw_cstr(out, "done"); fputc('e', out);
    fputc('e', out);
    fflush(out);
}

/* nREPL 0.8 "lookup" (nested info dict) and cider-style "info" (flat keys):
 * name/doc/arglists from the doc registry + fn arities. */
static void nrepl_lookup(FILE *out, NreplMsg *m, CloveEnv *env, const char *symname,
                         bool nested) {
    /* core docstrings live in docs.clj, lazily loaded; run the loader under a
     * handler frame so a broken docs file can't longjmp past the server loop */
    Clove *volatile info = NIL;
    ErrFrame fr;
    fr.prev = err_top; fr.vsp_save = vsp; fr.esp_save = eval_sp;
    fr.vm_tsp_save = vm_tsp; fr.ns_save = cur_reader_ns; fr.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL; fr.rd_line_save = rd_line;
    fr.rd_start_save = rd_line_start; fr.rd_file_save = rd_file_cell;
    err_top = &fr;
    if (setjmp(fr.jb) == 0) {
        Binding *ed = root_find(env_root(env), intern("clove/ensure-docs!", 18), NULL, false);
        if (ed && ed->value != NIL) apply(env_root(env), ed->value, NULL, 0);
        Clove *a1[1] = { mk_sym(intern(symname, strlen(symname))) };
        info = prim_doc_info(env_root(env), a1, 1);
        err_top = fr.prev;
    } else {
        err_top = fr.prev;
        vsp = fr.vsp_save; eval_sp = fr.esp_save; vm_tsp = fr.vm_tsp_save; cur_reader_ns = fr.ns_save; if (g_ns_binding && fr.nsvar_save) g_ns_binding->value = fr.nsvar_save;
        rd_line = fr.rd_line_save; rd_line_start = fr.rd_start_save;
        rd_file_cell = fr.rd_file_save;
        info = NIL;
    }
    resp_head(out, m);
    if (info != NIL && info->tag == CLOVE_MAP) {
        if (nested) { bw_cstr(out, "info"); fputc('d', out); }
        Clove *v;
        if (map_find(info, mk_kw(intern("name", 4)), &v) && v->tag == CLOVE_STRING)
            bw_kv(out, "name", v->as.str);
        if (map_find(info, mk_kw(intern("doc", 3)), &v) && v != NIL && v->tag == CLOVE_STRING)
            bw_kv(out, "doc", v->as.str);
        if (map_find(info, mk_kw(intern("arglists", 8)), &v) && v != NIL && v->tag == CLOVE_LIST) {
            SBuf sb = {0};
            print_to(&sb, v, true);
            bw_cstr(out, "arglists-str");
            bw_str(out, sb.data ? sb.data : "", sb.len);
            free(sb.data);
        }
        if (nested) fputc('e', out);
    }
    bw_cstr(out, "status");
    fputc('l', out); bw_cstr(out, "done");
    if (info == NIL) bw_cstr(out, "no-info");
    fputc('e', out);
    fputc('e', out);
    fflush(out);
}

static void nrepl_eval(FILE *out, NreplMsg *m, CloveEnv *env, const char *code) {
    /* Capture interpreter stdout/stderr into protocol messages. */
    char *obuf = NULL, *ebuf = NULL;
    size_t olen = 0, elen = 0;
    FILE *oms = open_memstream(&obuf, &olen);
    FILE *ems = open_memstream(&ebuf, &elen);
    clove_out = oms; clove_err = ems;
    Clove *result = clove_eval_string(env, code);
    clove_out = NULL; clove_err = NULL;
    fclose(oms); fclose(ems);
    if (olen) resp_field(out, m, "out", obuf, olen);
    if (elen) resp_field(out, m, "err", ebuf, elen);
    free(obuf); free(ebuf);
    if (clove_eval_errored) {
        /* a throw/undefined-symbol: report eval-error, NOT a bogus value=nil */
        resp_status2(out, m, "eval-error", "done");
        return;
    }
    SBuf sb = {0};
    print_to(&sb, result, true);
    resp_field(out, m, "value", sb.data ? sb.data : "nil", sb.len);
    free(sb.data);
    resp_status(out, m, "done");
}

static void nrepl_serve_client(int fd, CloveEnv *env) {
    FILE *in = fdopen(fd, "r");
    FILE *out = fdopen(dup(fd), "w");
    if (!in || !out) { if (in) fclose(in); if (out) fclose(out); return; }
    static int session_counter = 0;
    NreplMsg m;
    while (nrepl_read(in, &m)) {
        const char *op = m.op ? m.op : "";
        if (!strcmp(op, "clone")) {
            char sid[64];
            /* UUID-shaped: Conjure parses the first 8 chars as hex */
            snprintf(sid, sizeof sid, "%08x-0000-4000-8000-000000000000", ++session_counter);
            resp_head(out, &m);
            bw_kv(out, "new-session", sid);
            bw_cstr(out, "status");
            fputc('l', out); bw_cstr(out, "done"); fputc('e', out);
            fputc('e', out);
            fflush(out);
        } else if (!strcmp(op, "describe")) {
            resp_head(out, &m);
            bw_cstr(out, "ops");
            fputc('d', out);
            const char *ops[] = {"clone","describe","eval","load-file","close",
                                 "ls-sessions","interrupt","completions","complete",
                                 "lookup","info", NULL};
            for (int i = 0; ops[i]; i++) { bw_cstr(out, ops[i]); fputs("de", out); }
            fputc('e', out);
            bw_cstr(out, "versions");
            fputc('d', out);
            bw_cstr(out, "clove"); fputc('d', out);
            bw_kv(out, "version-string", "0.1");
            fputc('e', out);
            fputc('e', out);
            bw_cstr(out, "status");
            fputc('l', out); bw_cstr(out, "done"); fputc('e', out);
            fputc('e', out);
            fflush(out);
        } else if (!strcmp(op, "eval") && m.code) {
            nrepl_eval(out, &m, env, m.code);
        } else if (!strcmp(op, "load-file") && m.file) {
            nrepl_eval(out, &m, env, m.file);
        } else if ((!strcmp(op, "completions") || !strcmp(op, "complete")) && m.prefix) {
            nrepl_completions(out, &m, env, m.prefix);
        } else if ((!strcmp(op, "lookup") || !strcmp(op, "info")) && m.sym) {
            nrepl_lookup(out, &m, env, m.sym, !strcmp(op, "lookup"));
        } else if (!strcmp(op, "close") || !strcmp(op, "ls-sessions")
                   || !strcmp(op, "interrupt")) {
            resp_status(out, &m, "done");
        } else {
            resp_status(out, &m, "done");  /* unknown op: ack so clients move on */
        }
        nrepl_free(&m);
    }
    fclose(in);
    fclose(out);
}

#endif  /* _WIN32 (nREPL helpers) */

static int nrepl_server(CloveEnv *env, int port) {
    clove_interactive = true;
#ifdef _WIN32
    /* nREPL wraps the client socket in a FILE* via fdopen(); Windows sockets
     * are not C file descriptors, so this loop can't run as-is. */
    (void)env; (void)port;
    fprintf(stderr, "nREPL server is not supported on Windows builds\n");
    return 1;
#else
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    clove_no_sigpipe(srv);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(srv, 1) < 0) { perror("listen"); return 1; }
    FILE *pf = fopen(".nrepl-port", "w");   /* editors auto-discover this */
    if (pf) { fprintf(pf, "%d", port); fclose(pf); }
    fprintf(stderr, "clove nREPL server on 127.0.0.1:%d\n", port);
    for (;;) {
        gc_idle();
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;
        clove_no_sigpipe(fd);
        nrepl_serve_client(fd, env);   /* one client at a time */
    }
#endif  /* _WIN32 */
}

/* ───── subcommands ──────────────────────────────────────────────────── */

static void usage(FILE *f) {
    fputs(
        "clove " CLOVE_VERSION " — a small Clojure in C\n"
        "\n"
        "usage: clove [subcommand] [args]\n"
        "\n"
        "  clove                       interactive REPL (piped stdin: run it)\n"
        "  clove <file.clj> [args]     run a script (args land in *args*)\n"
        "\n"
        "subcommands:\n"
        "  run <file> [args]          run a script (explicit form)\n"
        "  run <task> [args]          run a task from ./clove.edn (bb-tasks style)\n"
        "  tasks                      list ./clove.edn's tasks with their docs\n"
        "  new <name>                 scaffold a project: src, test, clove.edn\n"
        "  -m <namespace> [args]      require the ns, call its -main (like bb -m)\n"
        "  eval <expr...>             evaluate, print the last value (alias -e)\n"
        "  repl                       interactive REPL\n"
        "  nrepl [port]               nREPL server for editors (default 7888)\n"
        "  notebook <file|dir> [port] live literate notebook (default 7878);\n"
        "                             dir: any .clj saved in the tree is shown\n"
        "  notebook <file> -o <html>  static notebook build\n"
        "    -S [--wasm-url URL]      standalone: embed clove as wasm, cells re-run\n"
        "                             in the browser (needs emcc once)\n"
        "  notebook --wasm <out.js>   write the wasm interpreter, for --wasm-url\n"        "  test [files...]            run deftests, exit 1 on failure; no args:\n"
        "                             glob *_test.clj(c) under .\n"
        "  judge [-a|-i] <files...>   inline snapshot tests: fill in/verify\n"
        "                             (test expr) results; -a apply, -i review\n"
        "  lint <files...>            reader syntax check, full error rendering\n"
        "  fmt [check] <files...>     format with cljfmt (fix in place; check only)\n"
        "  bundle <file> <out>        script + runtime → one native binary;\n"
        "                             calls -main (argv) if the script defines one\n"
        "  bundle -m <ns> <out>       bundle a namespace, entrypoint its -main\n"
        "    --static --windows       static Linux binary / cross-compile a .exe\n"
        "    --library                a shared library with a C API instead\n"
        "    --cc= --cflags= --libs=  pass a compiler and flags through\n"
        "  watch <file> [args]        run the script, rerun whenever it changes\n"
        "  vendor [src|deps.edn]      copy a library's .clj sources into ./vendor;\n"
        "                             no arg: resolve ./deps.edn's :deps transitively\n"
        "  doctor                     print resolved load path + batteries\n"
        "  update                     install the latest release over this one\n"
        "  version                    print version\n"
        "  help                       this text\n",
        f);
}

static void set_args(CloveEnv *env, int argc, char **argv, int from) {
    Clove *as = mk_empty_vec();
    for (int i = from; i < argc; i++)
        as = vec_conj1(as, mk_str(argv[i], strlen(argv[i])));
    env_define_root(env, intern("*args*", 6), as);
    /* Clojure/bb scripts read *command-line-args*: a seq of the args, nil when none */
    env_define_root(env, intern("*command-line-args*", 19), vec_len(as) ? to_seq(as) : NIL);
}

/* Run an internal clj program string. Errors render and exit 1; with
 * truthy_exit, a falsy final value also exits 1 (e.g. run-tests). */
static int run_subprogram(CloveEnv *env, const char *src, bool truthy_exit) {
    Clove *last = clove_eval_string(env, src);
    if (clove_eval_errored) return 1;
    return (truthy_exit && (last == NIL || last == FALSE)) ? 1 : 0;
}

/* Like run_subprogram, but an integer final value becomes the exit status
 * (-main returning an int, bb-style). Shared rule with bundled binaries. */
static int run_subprogram_int_exit(CloveEnv *env, const char *src) {
    Clove *last = clove_eval_string(env, src);
    if (clove_eval_errored) return 1;
    return (last != NIL && last->tag == CLOVE_INT) ? (int)last->as.i : 0;
}

/* `clove lint`: reader-level syntax check, Elm-style errors with carets. */
static int lint_file(CloveEnv *env, const char *path) {
    (void)env;
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "lint: cannot open %s\n", path); return 1; }
    if (setjmp(err_jmp) != 0) { print_error(); vsp = 0; eval_sp = 0; vm_tsp = 0; rd_line = 0; return 1; }
    SBuf sb = {0};
    sb_read_all(&sb, f);
    fclose(f);
    err_src_name = path;
    err_src_text = sb.data;         /* retained: error rendering may use it */
    rd_line = 1;
    rd_file_cell = mk_str(path, strlen(path));
    const char *p = sb.data;
    while (*p) {
        skip_ws(&p);
        if (!*p) break;
        if (!read_form(&p)) break;
    }
    rd_line = 0;
    return 0;
}

static int run_script(CloveEnv *env, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return 1; }
    err_src_name = path;
    int rc = run_stream(env, f, path);
    fclose(f);
    return rc;
}

/* `clove watch <file> [args]` — run the script, rerun when its mtime changes.
 * Each run is a fresh child process (clean slate: no stale defs, no leaked
 * state), so this is exec-based rather than in-process. The 200ms poll is
 * portable everywhere stat is. A run in progress is not interrupted — the
 * next change is picked up when it finishes. */
static void watch_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static int run_watch(int argc, char **argv) {
    if (argc < 3) { usage(stderr); return 1; }
    const char *file = argv[2];
    char exe[4096];
    if (!exe_path(exe, sizeof exe)) {
        fprintf(stderr, "watch: cannot locate own executable\n");
        return 1;
    }
    SBuf cmd = {0};   /* "exe" "file" "arg"... — double quotes work in sh and cmd */
    for (int i = 0; i < argc - 1; i++) {
        const char *a = i == 0 ? exe : argv[i + 1];
        if (i) sb_putc(&cmd, ' ');
        sb_putc(&cmd, '"');
        for (const char *c = a; *c; c++) {
            if (*c == '"' || *c == '\\') sb_putc(&cmd, '\\');
#ifndef _WIN32
            /* sh expands $ and ` even inside double quotes; cmd does not */
            else if (*c == '$' || *c == '`') sb_putc(&cmd, '\\');
#endif
            sb_putc(&cmd, *c);
        }
        sb_putc(&cmd, '"');
    }
    bool color = isatty(fileno(stderr));
    const char *DIM = color ? "\033[2m" : "";
    const char *OFF = color ? "\033[0m" : "";
    time_t last = (time_t)-1;
    int runs = 0;
    for (;;) {
        struct stat st;
        if (stat(file, &st) != 0) {
            fprintf(stderr, "watch: cannot stat %s\n", file);
            free(cmd.data);
            return 1;
        }
        if (st.st_mtime != last) {
            last = st.st_mtime;
            if (runs++) fprintf(stderr, "\n%s\u2500\u2500 watch: %s changed, rerunning \u2500\u2500%s\n", DIM, file, OFF);
            int rc = system(cmd.data);
#ifndef _WIN32
            if (rc != -1 && WIFSIGNALED(rc) &&
                (WTERMSIG(rc) == SIGINT || WTERMSIG(rc) == SIGTERM)) {
                free(cmd.data);
                return 130;   /* the user ^C'd the child: stop watching too */
            }
            int shown = rc == -1 ? -1 : WIFEXITED(rc) ? WEXITSTATUS(rc) : rc;
#else
            int shown = rc;
#endif
            fprintf(stderr, "%s\u2500\u2500 watch: exit %d \u2014 waiting for changes to %s \u2500\u2500%s\n",
                    DIM, shown, file, OFF);
        }
        watch_sleep_ms(200);
    }
}

/* `clove doctor` — print the resolved environment so "why isn't my require
 * finding anything" is a ten-second question, not a debugging session. */
static int run_doctor(CloveEnv *env) {
    char exe[4096];
    printf("clove %s\n", CLOVE_VERSION);
    printf("executable:     %s\n", exe_path(exe, sizeof exe) ? exe : "(unknown)");
    printf("built sharedir: %s\n", CLOVE_SHAREDIR);
    printf("load path:\n");
    bool docs = false, vend = false;
    char hit_docs[640] = "", hit_vend[640] = "";
    Binding *b = root_find(env_root(env), intern("*load-path*", 11), NULL, false);
    if (b && b->value != NIL && b->value->tag == CLOVE_VECTOR) {
        for (size_t i = 0; i < vec_len(b->value); i++) {
            Clove *d = vec_nth(b->value, i);
            if (d == NIL || d->tag != CLOVE_STRING) continue;
            struct stat st;
            bool ok = stat(d->as.str, &st) == 0 && S_ISDIR(st.st_mode);
            printf("  %-8s %s\n", ok ? "ok" : "missing", d->as.str);
            char p[600];
            FILE *f;
            snprintf(p, sizeof p, "%s/docs.clj", d->as.str);
            if (!docs && (f = fopen(p, "r"))) { fclose(f); docs = true; snprintf(hit_docs, sizeof hit_docs, "%s", p); }
            snprintf(p, sizeof p, "%s/clojure/set.clj", d->as.str);
            if (!vend && (f = fopen(p, "r"))) { fclose(f); vend = true; snprintf(hit_vend, sizeof hit_vend, "%s", p); }
        }
    }
    printf("batteries:      %s\n",
           docs ? hit_docs : "NOT FOUND (no docs.clj on the load path) - `make install`, or run from the repo");
    printf("vendored libs:  %s\n",
           vend ? hit_vend : "NOT FOUND (no clojure/set.clj on the load path) - requires of clojure.* will fail");
    return (docs && vend) ? 0 : 1;
}

/* `clove update` — run the current install.sh on the prefix this binary is
 * installed under. exec replaces this process, so its exit status is ours. */
static int run_update(void) {
#ifdef _WIN32
    fputs("clove update: not supported on Windows; download the latest release from\n"
          "  https://github.com/alexalemi/clove/releases\n", stderr);
    return 1;
#else
    char exe[4096], src[4096 + 32];
    size_t n = exe_path(exe, sizeof exe) ? strlen(exe) : 0, tail = strlen("/bin/clove");
    bool installed = n > tail && !strcmp(exe + n - tail, "/bin/clove");
    if (installed) {
        exe[n - tail] = '\0';
        snprintf(src, sizeof src, "%s/share/clove/clove.c", exe);
        installed = access(src, R_OK) == 0;
    }
    if (!installed) {
        fputs("clove update: this clove was not set up by install.sh or make install.\n"
              "  In a source checkout, use: git pull && make\n", stderr);
        return 1;
    }
    /* The script is fetched whole before any of it runs: piping into sh would
     * exit 0 when the download fails. $0 must not name a file, or install.sh
     * could take the current directory for a checkout. */
    static const char script[] =
        "u=https://raw.githubusercontent.com/alexalemi/clove/main/install.sh\n"
        "if command -v curl >/dev/null 2>&1; then s=$(curl -fsSL \"$u\")\n"
        "elif command -v wget >/dev/null 2>&1; then s=$(wget -qO- \"$u\")\n"
        "else echo 'clove update: need curl or wget' >&2; exit 1; fi\n"
        "if [ $? -ne 0 ] || [ -z \"$s\" ]; then echo \"clove update: could not download $u\" >&2; exit 1; fi\n"
        "exec sh -c \"$s\" '' --prefix \"$1\" --update-from \"$2\"\n";
    clove_child_limits();
    execlp("sh", "sh", "-c", script, "clove-update", exe, CLOVE_VERSION, (char *)NULL);
    perror("clove update: sh");
    return 1;
#endif
}

int main(int argc, char **argv) {
    /* Deep lazy chains recurse eval on the C stack; give it room. The
     * kernel grows the main stack on demand up to the soft limit, and
     * the conservative GC only scans the used portion. (The iterative
     * eval that removes this need is future bytecode-VM work.) */
#ifndef _WIN32
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        rlim_t want = 1024ul * 1024 * 1024;   /* 1 GB */
        if (rl.rlim_max != RLIM_INFINITY && want > rl.rlim_max) want = rl.rlim_max;
        if (want > rl.rlim_cur) {
            rlim_t orig = rl.rlim_cur;
            rl.rlim_cur = want;
            if (setrlimit(RLIMIT_STACK, &rl) == 0) clove_orig_stack_limit = (unsigned long long)orig;
        }
    }
#endif
    if (getenv("CLOVE_UNBUFFERED")) {
        /* Diagnostic mode: redirected stdout is fully buffered, so a crash
         * loses the tail and stderr interleaves out of order — unbuffered
         * output makes "last line printed" pinpoint the dying form. */
        setvbuf(stdout, NULL, _IONBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
    }
    clove_set_stack_base(&argc);  /* top-of-stack anchor for conservative GC */
    CloveEnv *env = clove_new_env();
    const char *cmd = argc > 1 ? argv[1] : NULL;

    if (!cmd) {
        set_args(env, argc, argv, 2);
        if (!isatty(0)) { err_src_name = "<stdin>"; return run_stream(env, stdin, "<stdin>"); }
        return run_repl(env);
    }

    /* Exact subcommand names win; `clove run <file>` is the escape hatch
     * for a script file that happens to be named like one. */
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
        usage(stdout);
        return 0;
    }
    if (!strcmp(cmd, "version") || !strcmp(cmd, "--version")) {
        printf("clove %s\n", CLOVE_VERSION);
        return 0;
    }
    if (!strcmp(cmd, "doctor") || !strcmp(cmd, "--doctor")) return run_doctor(env);
    if (!strcmp(cmd, "update")) {
        if (argc > 2) { fputs("usage: clove update\n", stderr); return 1; }
        return run_update();
    }
    if (!strcmp(cmd, "watch") || !strcmp(cmd, "--watch")) return run_watch(argc, argv);
    if (!strcmp(cmd, "repl")) {
        set_args(env, argc, argv, 2);
        return run_repl(env);
    }
    if (!strcmp(cmd, "nrepl") || !strcmp(cmd, "--nrepl"))
        return nrepl_server(env, argc > 2 ? atoi(argv[2]) : 7888);
    if (!strcmp(cmd, "run")) {
        /* `clove run <file>` runs a script; `clove run <task>` runs a task
         * from ./clove.edn (tasks.clj); bare `clove run` lists the tasks. */
        struct stat rst;
        if (argc >= 3 && stat(argv[2], &rst) == 0 && S_ISREG(rst.st_mode)) {
            set_args(env, argc, argv, 3);
            return run_script(env, argv[2]);
        }
        set_args(env, argc, argv, 2);
        return run_subprogram_int_exit(env, "(require '[tasks]) (tasks/run-main *args*)");
    }
    if (!strcmp(cmd, "tasks")) {
        set_args(env, argc, argv, 2);
        return run_subprogram_int_exit(env, "(require '[tasks]) (tasks/list-main *args*)");
    }
    if (!strcmp(cmd, "new")) {
        set_args(env, argc, argv, 2);
        return run_subprogram_int_exit(env, "(require '[tasks]) (tasks/new-main *args*)");
    }
    if (!strcmp(cmd, "-m") || !strcmp(cmd, "--main")) {
        /* clove -m <ns> [args] — require the namespace, then call its -main
         * with the remaining args (as strings), like `bb -m` / `clojure -m`. */
        if (argc < 3) { fputs("usage: clove -m <namespace> [args]\n", stderr); return 1; }
        const char *ns = argv[2];
        set_args(env, argc, argv, 3);   /* args after the ns land in *args* */
        static char prog[1024];   /* static: see `fmt` below on main's frame */
        snprintf(prog, sizeof prog,
                 "(require '[%s])"
                 "(let [m (or (clove/resolve-maybe \"%s/-main\")"
                 "            (clove/resolve-maybe \"-main\"))]"
                 "  (if m (apply m *args*)"
                 "    (throw (ex-info \"no -main found in %s\" {}))))",
                 ns, ns, ns);
        return run_subprogram_int_exit(env, prog);
    }
    if (!strcmp(cmd, "eval") || !strcmp(cmd, "-e")) {
        if (argc < 3) { fputs("usage: clove eval <expr...>\n", stderr); return 1; }
        set_args(env, argc, argv, 3);
        if (setjmp(err_jmp) != 0) { print_error(); return 1; }
        Clove *volatile last = NIL;
        for (int i = 2; i < argc; i++) {
            const char *p = argv[i];
            /* `clove -e A -e B` (the clojure/bb spelling): a repeated flag
             * separates expressions, it is not itself one */
            if (!strcmp(p, "-e") && i + 1 < argc) continue;
            while (*p) {
                skip_ws(&p);
                if (!*p) break;
                Clove *form = read_form(&p);
                if (!form) break;
                last = eval(env, form);
            }
        }
        if (last != NIL) { print(last); fputc('\n', stdout); }
        return 0;
    }
    if (!strcmp(cmd, "notebook") || !strcmp(cmd, "clerk")) {
        set_args(env, argc, argv, 2);
        return run_subprogram(env, "(load-file \"clerk.clj\") (clerk/main)", false);
    }
    if (!strcmp(cmd, "vendor")) {
        /* clove vendor [source] — thin CLI over clove/vendor-main!: with no
         * argument (or a deps.edn path) it resolves ./deps.edn's :deps
         * transitively; a coord/URL fetches that one library. Also callable
         * from the REPL as (vendor! "user/repo"). */
        set_args(env, argc, argv, 2);
        return run_subprogram(env, "(clove/vendor-main!)", true);
    }
    if (!strcmp(cmd, "test")) {
        set_args(env, argc, argv, 2);
        /* No file arguments: discover *_test.clj(c) from . rather than loading
         * nothing and exiting 0 -- a green result that tested nothing is worse
         * than an error. Explicit arguments always win. */
        return run_subprogram(env,
            "(load-file \"test.clj\")"
            "(let [fs (if (seq *args*) (vec *args*) (clove/find-test-files))]"
            "  (if (empty? fs)"
            "    (do (println \"clove test: no *_test.clj or *_test.cljc files found under .\")"
            "        false)"
            "    (do (when-not (seq *args*)"
            "          (println (str \"testing \" (count fs) \" file(s): \" (str/join \" \" fs))))"
            "        (doseq [f fs] (load-file f))"
            "        (run-tests))))", true);
    }
    if (!strcmp(cmd, "lint")) {
        if (argc < 3) { fputs("usage: clove lint <files...>\n", stderr); return 1; }
        int bad = 0;
        for (int i = 2; i < argc; i++) bad += lint_file(env, argv[i]);
        if (!bad) printf("%d file%s, no reader errors\n", argc - 2, argc == 3 ? "" : "s");
        return bad ? 1 : 0;
    }
    if (!strcmp(cmd, "fmt")) {
        /* thin wrapper over cljfmt (https://github.com/weavejester/cljfmt):
         *   clove fmt <files>        -> cljfmt fix <files>   (format in place)
         *   clove fmt check <files>  -> cljfmt check <files>  (verb passes through)
         * exec replaces this process, so cljfmt's streams and exit code are ours. */
        int base = 2;
        const char *verb = "fix";
        if (argc > 2 && (!strcmp(argv[2], "fix") || !strcmp(argv[2], "check"))) {
            verb = argv[2]; base = 3;
        }
        int n = argc - base;
        if (n > 4090) { fputs("clove fmt: too many arguments\n", stderr); return 1; }
        /* on the heap: main's frame is scanned by the GC for the whole run,
         * and 32 KB of never-written slots there showed it whatever the C
         * runtime left behind (on Windows, a word that later fell inside
         * a vector and kept it alive) */
        char **av = xmalloc(sizeof(char *) * (size_t)(n + 3));
        int k = 0;
        av[k++] = (char *)"cljfmt";
        av[k++] = (char *)verb;
        for (int i = base; i < argc; i++) av[k++] = argv[i];
        av[k] = NULL;
        clove_child_limits();
        execvp("cljfmt", av);
        fprintf(stderr,
            "clove fmt: cljfmt not found on PATH.\n"
            "  clove fmt wraps cljfmt; install the native binary from\n"
            "  https://github.com/weavejester/cljfmt (or `brew install cljfmt`).\n");
        return 127;
    }
    if (!strcmp(cmd, "judge")) {
        /* inline snapshot tests; judge/main returns the exit code (2 on
         * load errors so editors can tell them from test failures) */
        set_args(env, argc, argv, 2);
        if (setjmp(err_jmp) != 0) { print_error(); return 2; }
        /* require (not load-file) so the file's `(ns judge)` is active during
         * the READ — its bare defns get home-ns "judge", so the runner's
         * internal bare references resolve to judge/… . */
        const char *prog = "(require '[judge]) (apply judge/-main *args*)";
        Clove *last = NIL;
        while (*prog) {
            skip_ws(&prog);
            if (!*prog) break;
            Clove *f2 = read_form(&prog);
            if (!f2) break;
            last = eval(env, f2);
        }
        return (last != NIL && last->tag == CLOVE_INT) ? (int)last->as.i : 0;
    }
    if (!strcmp(cmd, "bundle")) {
        /* Just require "some args" here — bundle.clj owns the real arg
         * grammar (flags like --static/--cc=/-m), so a strict positional
         * count in C would reject every flag it documents. */
        if (argc < 3) { fputs("usage: clove bundle [-m <ns>] [flags] [script.clj] <output>\n", stderr); return 1; }
        set_args(env, argc, argv, 2);
        return run_subprogram(env, "(load-file \"bundle.clj\")", false);
    }
    if (cmd[0] == '-') {            /* unknown flag: complain, show help */
        fprintf(stderr, "clove: unknown option %s\n\n", cmd);
        usage(stderr);
        return 1;
    }
    /* default: treat as a script path */
    set_args(env, argc, argv, 2);
    return run_script(env, cmd);
}
