/* os.h -- sockets, processes, the shell and FFI: what lets a script reach
 * outside the interpreter (file IO and stdin are in clove.c).
 *
 * Copyright (c) 2026 Alex Alemi and contributors.
 * SPDX-License-Identifier: EPL-1.0
 *
 * clove.c includes this when CLOVE_OS is defined, as it is for the clove
 * command. Nothing in clove.c's prelude or compat.h may depend on it.
 */

#ifdef _WIN32
#define sock_close closesocket
#define popen      _popen
#define pclose     _pclose
#define WEXITSTATUS(s) (s)            /* _pclose already returns the exit code */
#define RTLD_NOW   0
#define RTLD_LOCAL 0
static void *dlopen(const char *path, int flags) {
    (void)flags; return (void *)LoadLibraryA(path);
}
static void *dlsym(void *h, const char *sym) {
    return (void *)(uintptr_t)GetProcAddress((HMODULE)h, sym);
}
static int dlclose(void *h) { return FreeLibrary((HMODULE)h) ? 0 : -1; }
static const char *dlerror(void) { return "dynamic load failed"; }
static int clove_wsa_init(void) {   /* idempotent winsock startup */
    static int done = 0;
    if (!done) { WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1; done = 1; }
    return 0;
}
#else
#define sock_close close
#define clove_wsa_init() 0
#endif

/* macOS lacks MSG_NOSIGNAL, so sockets are marked SO_NOSIGPIPE at creation:
 * a peer hangup then surfaces as EPIPE instead of a process-killing signal.
 * No-op on Linux/Windows (MSG_NOSIGNAL / no SIGPIPE respectively). */
static void clove_no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

/* ── processes ── */

#ifndef _WIN32
extern char **environ;
#endif

/* main() raises the soft stack limit to 1 GB for deep recursion, and child
 * processes would inherit it. glibc sizes each new thread's stack from that
 * limit, so a threaded program started from clove (Chrome, for one) asked
 * for 1 GB per thread and failed in pthread_create. Children get the limit
 * clove started with: fork children reset it before exec, and commands run
 * through popen get a ulimit prefix. 0 when main didn't raise it. */
#ifndef _WIN32
static unsigned long long clove_orig_stack_limit;
#endif

static void clove_child_limits(void) {
#ifndef _WIN32
    struct rlimit rl;
    if (clove_orig_stack_limit && getrlimit(RLIMIT_STACK, &rl) == 0) {
        rl.rlim_cur = (rlim_t)clove_orig_stack_limit;
        setrlimit(RLIMIT_STACK, &rl);
    }
#endif
}

/* Exit code from a wait/pclose status: 128+signal when the child was killed,
 * as a shell reports it. -1 when pclose itself failed. */
static int wait_code(int status) {
    if (status == -1) return -1;
#ifdef _WIN32
    return status;        /* _pclose already returns the exit code */
#else
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

static void sb_child_limits(SBuf *b) {
#ifndef _WIN32
    if (clove_orig_stack_limit) {
        char t[64];
        snprintf(t, sizeof t, "ulimit -S -s %llu 2>/dev/null; ", clove_orig_stack_limit / 1024);
        sb_puts(b, t);
    }
#else
    (void)b;
#endif
}

#ifdef _WIN32
#include <io.h>      /* _open_osfhandle */
#include <fcntl.h>   /* _O_RDONLY, _O_BINARY */
/* Quote one argument for CommandLineToArgvW / the MSVCRT argv parser:
 * backslashes double only before a quote or the closing quote. */
static void win_quote_arg(SBuf *cmd, const char *a) {
    if (*a && !strpbrk(a, " \t\n\v\"")) { sb_puts(cmd, a); return; }
    sb_putc(cmd, '"');
    for (const char *p = a;; p++) {
        size_t bs = 0;
        while (*p == '\\') { p++; bs++; }
        if (!*p) { for (size_t i = 0; i < bs * 2; i++) sb_putc(cmd, '\\'); break; }
        size_t nb = *p == '"' ? bs * 2 + 1 : bs;
        for (size_t i = 0; i < nb; i++) sb_putc(cmd, '\\');
        sb_putc(cmd, *p);
    }
    sb_putc(cmd, '"');
}

/* An inheritable handle on a new, uniquely named temp file that is deleted
 * when the last handle on it closes. */
static HANDLE win_temp_handle(void) {
    char dir[MAX_PATH + 1], name[MAX_PATH + 1];
    DWORD n = GetTempPathA(sizeof dir, dir);
    if (n == 0 || n > sizeof dir || !GetTempFileNameA(dir, "clv", 0, name))
        return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, 1 };   /* inheritable */
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) DeleteFileA(name);
    return h;
}

/* Read a temp handle from the start into sb, then close it (deleting the file). */
static void win_read_handle(SBuf *sb, HANDLE h) {
    SetFilePointer(h, 0, NULL, FILE_BEGIN);
    int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
    FILE *f = fd >= 0 ? _fdopen(fd, "rb") : NULL;
    if (!f) { if (fd >= 0) _close(fd); else CloseHandle(h); return; }
    sb_read_all(sb, f);
    fclose(f);
}
#endif

/* (clove/proc* argv in env dir) → {:exit n :out s :err s}: run a program
 * with an argument vector (no shell), as clojure.java.shell/sh does. in is a
 * string fed to stdin (or nil); env a map that REPLACES the environment (or
 * nil); dir the working directory (or nil). */
static Clove *prim_proc(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 1 || argv[0] == NIL || argv[0]->tag != CLOVE_VECTOR || vec_len(argv[0]) == 0)
        clove_error("sh: expected a command and arguments");
    Clove *av = argv[0];
    size_t n = vec_len(av);
    Clove *in = nargs > 1 ? argv[1] : NIL;
    Clove *envm = nargs > 2 ? argv[2] : NIL;
    Clove *dir = nargs > 3 ? argv[3] : NIL;
    SBuf out = {0}, err = {0};
    sb_grow(&out, 1); out.data[0] = '\0';
    sb_grow(&err, 1); err.data[0] = '\0';
    int code = -1;
#ifdef _WIN32
    /* No fork and no shell: CreateProcess gets a command line quoted so the
     * child's argv parser hands back the same strings. stdin, stdout and
     * stderr are fresh temp files that delete themselves when closed. */
    SBuf cmd = {0};
    for (size_t i = 0; i < n; i++) {
        SBuf a = {0}; str_to(&a, vec_nth(av, i));
        if (i) sb_putc(&cmd, ' ');
        win_quote_arg(&cmd, a.data ? a.data : "");
        free(a.data);
    }
    SBuf envb = {0};
    if (envm != NIL && envm->tag == CLOVE_MAP) {   /* "k=v\0k=v\0\0" */
        for (Clove *e = map_entry_list(envm); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            Clove *k = e->as.cons.head->as.cons.head;
            if (k != NIL && k->tag == CLOVE_KEYWORD) sb_puts(&envb, k->as.kw); else str_to(&envb, k);
            sb_putc(&envb, '=');
            str_to(&envb, e->as.cons.head->as.cons.tail);
            sb_putc(&envb, '\0');
        }
        sb_putc(&envb, '\0'); sb_putc(&envb, '\0');
    }
    const char *cdir = dir != NIL ? as_str(dir, "sh") : NULL;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, 1 };   /* inheritable */
    HANDLE hin, hout = win_temp_handle(), herr = win_temp_handle();
    if (in != NIL) {
        hin = win_temp_handle();
        SBuf ib = {0}; str_to(&ib, in);
        DWORD w = 0;
        if (hin != INVALID_HANDLE_VALUE && ib.len) WriteFile(hin, ib.data, (DWORD)ib.len, &w, NULL);
        free(ib.data);
        if (hin != INVALID_HANDLE_VALUE) SetFilePointer(hin, 0, NULL, FILE_BEGIN);
    } else hin = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (hin == INVALID_HANDLE_VALUE || hout == INVALID_HANDLE_VALUE || herr == INVALID_HANDLE_VALUE) {
        if (hin != INVALID_HANDLE_VALUE) CloseHandle(hin);
        if (hout != INVALID_HANDLE_VALUE) CloseHandle(hout);
        if (herr != INVALID_HANDLE_VALUE) CloseHandle(herr);
        free(cmd.data); free(envb.data); free(out.data); free(err.data);
        clove_error_cls("IOException", "sh: cannot create temp files");
    }
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hin; si.hStdOutput = hout; si.hStdError = herr;
    PROCESS_INFORMATION pi;
    if (CreateProcessA(NULL, cmd.data, NULL, NULL, 1 /* inherit handles */, 0, envb.data, cdir, &si, &pi)) {
        gc_idle();
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD ec = 1;
        GetExitCodeProcess(pi.hProcess, &ec);
        code = (int)ec;
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    } else {
        code = 127;   /* what the POSIX child reports; the sh wrapper throws on it */
        char msg[512];
        snprintf(msg, sizeof msg, "Cannot run program \"%s\": error %lu\n",
                 as_str(vec_nth(av, 0), "sh"), (unsigned long)GetLastError());
        sb_puts(&err, msg);
    }
    free(cmd.data); free(envb.data);
    CloseHandle(hin);
    win_read_handle(&out, hout);
    win_read_handle(&err, herr);
#else
    char **cargv = xmalloc(sizeof(char *) * (n + 1));
    SBuf *parts = xmalloc(sizeof(SBuf) * n);
    for (size_t i = 0; i < n; i++) {
        memset(&parts[i], 0, sizeof(SBuf));
        sb_grow(&parts[i], 1); parts[i].data[0] = '\0';
        str_to(&parts[i], vec_nth(av, i));
        cargv[i] = parts[i].data;
    }
    cargv[n] = NULL;
    char **cenv = NULL;
    SBuf envbuf = {0};
    size_t nenv = 0;
    if (envm != NIL && envm->tag == CLOVE_MAP) {
        Clove *es = map_entry_list(envm);
        for (Clove *e = es; e && e->tag == CLOVE_LIST; e = e->as.cons.tail) nenv++;
        cenv = xmalloc(sizeof(char *) * (nenv + 1));
        size_t i = 0;
        for (Clove *e = es; e && e->tag == CLOVE_LIST; e = e->as.cons.tail, i++) {
            SBuf kv = {0};
            Clove *k = e->as.cons.head->as.cons.head;
            if (k != NIL && k->tag == CLOVE_KEYWORD) sb_puts(&kv, k->as.kw); else str_to(&kv, k);
            sb_putc(&kv, '=');
            str_to(&kv, e->as.cons.head->as.cons.tail);
            cenv[i] = kv.data;
        }
        cenv[nenv] = NULL;
    }
    (void)envbuf;
    const char *cdir = dir != NIL ? as_str(dir, "sh") : NULL;
    SBuf inb = {0};
    if (in != NIL) str_to(&inb, in);
    int pfd[6] = {-1, -1, -1, -1, -1, -1};
    int *pin = pfd, *pout = pfd + 2, *perr = pfd + 4;
    bool piped = pipe(pin) == 0 && pipe(pout) == 0 && pipe(perr) == 0;
    pid_t pid = -1;
    if (piped) { fflush(stdout); fflush(stderr); pid = fork(); }
    if (pid < 0) {
        int e = errno;
        for (int i = 0; i < 6; i++) if (pfd[i] >= 0) close(pfd[i]);
        for (size_t i = 0; i < n; i++) free(parts[i].data);
        free(parts); free(cargv); free(inb.data); free(out.data); free(err.data);
        if (cenv) { for (size_t i = 0; i < nenv; i++) free(cenv[i]); free(cenv); }
        clove_error_cls("IOException", "sh: %s failed: %s", piped ? "fork" : "pipe", strerror(e));
    }
    if (pid == 0) {
        dup2(pin[0], 0); dup2(pout[1], 1); dup2(perr[1], 2);
        close(pin[0]); close(pin[1]); close(pout[0]); close(pout[1]); close(perr[0]); close(perr[1]);
        if (cdir && chdir(cdir) != 0) { fprintf(stderr, "sh: cannot cd to %s\n", cdir); _exit(127); }
        if (cenv) environ = cenv;
        clove_child_limits();
        execvp(cargv[0], cargv);
        fprintf(stderr, "Cannot run program \"%s\": %s\n", cargv[0], strerror(errno));
        _exit(127);
    }
    close(pin[0]); close(pout[1]); close(perr[1]);
    size_t inoff = 0;
    if (inb.len == 0) { close(pin[1]); pin[1] = -1; }
    else fcntl(pin[1], F_SETFL, fcntl(pin[1], F_GETFL) | O_NONBLOCK);
    int open_fds = 2;
    gc_idle();
    while (open_fds > 0 || pin[1] >= 0) {
        struct pollfd fds[3]; int nf = 0;
        int io = -1, ie = -1, ii = -1;
        if (pout[0] >= 0) { fds[nf].fd = pout[0]; fds[nf].events = POLLIN; io = nf++; }
        if (perr[0] >= 0) { fds[nf].fd = perr[0]; fds[nf].events = POLLIN; ie = nf++; }
        if (pin[1] >= 0) { fds[nf].fd = pin[1]; fds[nf].events = POLLOUT; ii = nf++; }
        if (poll(fds, (nfds_t)nf, -1) < 0) { if (errno == EINTR) continue; break; }
        char buf[4096];
        if (io >= 0 && fds[io].revents) {
            ssize_t k = read(pout[0], buf, sizeof buf);
            if (k > 0) { sb_grow(&out, (size_t)k); memcpy(out.data + out.len, buf, (size_t)k); out.len += (size_t)k; out.data[out.len] = '\0'; }
            else { close(pout[0]); pout[0] = -1; open_fds--; }
        }
        if (ie >= 0 && fds[ie].revents) {
            ssize_t k = read(perr[0], buf, sizeof buf);
            if (k > 0) { sb_grow(&err, (size_t)k); memcpy(err.data + err.len, buf, (size_t)k); err.len += (size_t)k; err.data[err.len] = '\0'; }
            else { close(perr[0]); perr[0] = -1; open_fds--; }
        }
        if (ii >= 0 && fds[ii].revents) {
            if (fds[ii].revents & (POLLERR | POLLHUP)) { close(pin[1]); pin[1] = -1; }
            else {
                ssize_t k = write(pin[1], inb.data + inoff, inb.len - inoff);
                if (k > 0) inoff += (size_t)k;
                if (k < 0 && errno != EAGAIN) { close(pin[1]); pin[1] = -1; }
                else if (inoff >= inb.len) { close(pin[1]); pin[1] = -1; }
            }
        }
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    code = wait_code(status);
    for (size_t i = 0; i < n; i++) free(parts[i].data);
    free(parts); free(cargv); free(inb.data);
    if (cenv) { for (size_t i = 0; i < nenv; i++) free(cenv[i]); free(cenv); }
#endif
    Clove *m = mk_map();
    m = map_assoc(m, mk_kw(intern("exit", 4)), mk_int(code));
    Clove *so = mk_str(out.data, out.len);
    m = map_assoc(m, mk_kw(intern("out", 3)), so);
    Clove *se = mk_str(err.data, err.len);
    m = map_assoc(m, mk_kw(intern("err", 3)), se);
    free(out.data); free(err.data);
    return m;
}

/* ── TCP primitives ──
 * Generic loopback TCP for clj-land servers (the clerk notebook uses them;
 * the nREPL server predates them and keeps its own loop). File descriptors
 * travel as plain ints, mirroring the FFI's pointers-as-ints convention. */

static Clove *prim_tcp_listen(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (clove_wsa_init() != 0) clove_error("tcp/listen: winsock init failed");
    int port = (int)as_int(argv[0], "tcp/listen");
    /* Optional host arg. Default 127.0.0.1 (loopback-only, the safe default
     * that nREPL relies on); pass "0.0.0.0" to listen on all interfaces, or a
     * specific dotted IP (e.g. a tailscale address) to bind just that one. */
    const char *host = nargs > 1 ? as_str(argv[1], "tcp/listen") : NULL;
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) clove_error("tcp/listen: cannot create socket");
    clove_no_sigpipe(srv);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    if (!host || !*host) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (!strcmp(host, "0.0.0.0") || !strcmp(host, "*")) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        addr.sin_addr.s_addr = inet_addr(host);
        if (addr.sin_addr.s_addr == INADDR_NONE)
            clove_error("tcp/listen: bad host address '%s'", host);
    }
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0) {
        sock_close(srv);
        clove_error("tcp/listen: cannot bind %s:%d (port in use?)",
                   host && *host ? host : "127.0.0.1", port);
    }
    if (listen(srv, 16) < 0) { sock_close(srv); clove_error("tcp/listen: listen failed"); }
    return mk_int(srv);
}

/* (tcp/accept srv timeout-ms) → client fd, or nil on timeout.
 * The timeout makes a single-threaded serve loop possible: each expiry is
 * a tick the caller can spend polling file mtimes. */
static Clove *prim_tcp_accept(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int srv = (int)as_int(argv[0], "tcp/accept");
    int timeout = nargs > 1 ? (int)as_int(argv[1], "tcp/accept") : -1;
    struct pollfd p = { .fd = srv, .events = POLLIN };
    if (timeout != 0) gc_idle_fd(srv);
    if (poll(&p, 1, timeout) <= 0) return NIL;
    int fd = accept(srv, NULL, NULL);
    if (fd >= 0) clove_no_sigpipe(fd);
    return fd < 0 ? NIL : mk_int(fd);
}

/* (tcp/recv fd) → string from one read (≤64K), or nil on EOF/error. */
static Clove *prim_tcp_recv(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int fd = (int)as_int(argv[0], "tcp/recv");
    char buf[65536];
    gc_idle_fd(fd);
    ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n <= 0) return NIL;
    return mk_str(buf, (size_t)n);
}

/* (tcp/send fd s) → true if fully sent, false on a dead peer.
 * MSG_NOSIGNAL: a browser closing an SSE stream must not SIGPIPE-kill us. */
static Clove *prim_tcp_send(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int fd = (int)as_int(argv[0], "tcp/send");
    Clove *v = argv[1];
    SBuf sb = {0};
    str_to(&sb, v);
    const char *p = sb.data ? sb.data : "";
    size_t left = sb.len;
    while (left > 0) {
        ssize_t n = send(fd, p, left, MSG_NOSIGNAL);
        if (n <= 0) { free(sb.data); return FALSE; }
        p += n;
        left -= (size_t)n;
    }
    free(sb.data);
    return TRUE;
}

static Clove *prim_tcp_close(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    sock_close((int)as_int(argv[0], "tcp/close"));
    return NIL;
}

/* (tcp/send-some* fd str start) → ONE non-blocking send of str[start..]. Returns
 * bytes written (≥0), -1 if it would block (caller should park on POLLOUT and
 * retry), or -2 on a dead peer. The backpressure primitive for csp's send!. */
static Clove *prim_tcp_send_some(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 2) clove_error("tcp/send-some*: (fd str [start])");
    int fd = (int)as_int(argv[0], "tcp/send-some*");
    char *s = as_str(argv[1], "tcp/send-some*");
    /* start and the result are byte counts */
    size_t total = argv[1]->tag == CLOVE_STRING ? argv[1]->as.strx.nbytes : strlen(s);
    size_t start = nargs > 2 ? (size_t)as_int(argv[2], "tcp/send-some*") : 0;
    if (start >= total) return mk_int(0);
    int flags = MSG_NOSIGNAL;
#ifdef MSG_DONTWAIT
    flags |= MSG_DONTWAIT;
#endif
    ssize_t n = send(fd, s + start, total - start, flags);
    if (n >= 0) return mk_int((int64_t)n);
    if (errno == EAGAIN || errno == EWOULDBLOCK) return mk_int(-1);
    return mk_int(-2);
}

/* (tcp/connect host port) → a connected client fd. */
static Clove *prim_tcp_connect(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (clove_wsa_init() != 0) clove_error("tcp/connect: winsock init failed");
    if (nargs < 2) clove_error("tcp/connect: (host port)");
    const char *host = as_str(argv[0], "tcp/connect");
    int port = (int)as_int(argv[1], "tcp/connect");
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) clove_error("tcp/connect: cannot create socket");
    clove_no_sigpipe(fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = strcmp(host, "localhost") ? inet_addr(host)
                                                      : htonl(INADDR_LOOPBACK);
    if (addr.sin_addr.s_addr == INADDR_NONE)
        { sock_close(fd); clove_error("tcp/connect: bad host '%s'", host); }
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0)
        { sock_close(fd); clove_error("tcp/connect: cannot reach %s:%d", host, port); }
    return mk_int(fd);
}

/* ── sh / FFI (the s7 cload model: generate glue C, compile, dlopen) ── */

static Clove *prim_sh(CloveEnv *env, Clove **argv, int nargs) {
    /* (sh "cmd") => {:exit n :out "captured stdout+stderr"} */
    (void)env;
    char *cmd = as_str(argv[0], "sh");
    SBuf full = {0};
    sb_child_limits(&full);
    sb_puts(&full, cmd);
    sb_puts(&full, " 2>&1");
    FILE *p = popen(full.data, "r");
    free(full.data);
    if (!p) clove_error("sh: popen failed");
    SBuf out = {0};
    sb_read_all(&out, p);
    int status = pclose(p);
    Clove *m = mk_map();
    m = map_assoc(m, mk_kw(intern("exit", 4)), mk_int(wait_code(status)));
    Clove *s = mk_str(out.data, out.len);
    free(out.data);
    m = map_assoc(m, mk_kw(intern("out", 3)), s);
    return m;
}

/* (clove/sh-lines* "cmd" f) → exit status. Like sh, but calls (f line) for
 * each line of output (stdout+stderr, newline stripped) as it arrives, so a
 * long-running command — a streaming curl — can be consumed incrementally.
 * An error thrown by f closes the pipe (the child sees SIGPIPE) and
 * propagates. */
static Clove *prim_sh_lines(CloveEnv *env, Clove **argv, int nargs) {
    if (nargs != 2) clove_error("clove/sh-lines*: expected cmd and fn");
    char *cmd = as_str(argv[0], "clove/sh-lines*");
    Clove *f = argv[1];
    SBuf full = {0};
    sb_child_limits(&full);
    sb_puts(&full, cmd);
    sb_puts(&full, " 2>&1");
    FILE *volatile p = popen(full.data, "r");
    free(full.data);
    if (!p) clove_error("clove/sh-lines*: popen failed");
    ErrFrame fr;
    fr.prev = err_top; fr.vsp_save = vsp; fr.esp_save = eval_sp;
    fr.vm_tsp_save = vm_tsp; fr.ns_save = cur_reader_ns; fr.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL; fr.rd_line_save = rd_line;
    fr.rd_start_save = rd_line_start; fr.rd_file_save = rd_file_cell;
    err_top = &fr;
    if (setjmp(fr.jb) != 0) {          /* f threw: close up, then rethrow */
        err_top = fr.prev;
        pclose(p);
        clove_raise();
    }
    SBuf line = {0};
    int c;
    for (;;) {
        c = fgetc(p);
        if (c == EOF || c == '\n') {
            if (c == EOF && line.len == 0) break;
            if (line.len && line.data[line.len-1] == '\r') line.len--;
            Clove *a[1] = { mk_str(line.data ? line.data : "", line.len) };
            line.len = 0;
            apply(env, f, a, 1);
            if (c == EOF) break;
        } else sb_putc(&line, (char)c);
    }
    free(line.data);
    err_top = fr.prev;
    return mk_int(wait_code(pclose(p)));
}

/* Vtable handed to FFI modules — generated glue marshals exclusively
 * through these, so modules need no clove symbols or headers. Append-only:
 * reordering breaks every compiled module. */
typedef struct {
    void *(*mk_int)(long long);
    void *(*mk_double)(double);
    void *(*mk_str)(const char *);
    void *(*nil)(void);
    long long (*as_int)(void *);
    double (*as_double)(void *);
    const char *(*as_str)(void *);
    void *(*nth_arg)(void *args, int i);
    void (*def_native)(void *env, const char *name, void *(*fn)(void *, void *, int));
    void (*error)(const char *msg);
    /* Appended for struct-by-value marshalling (raylib et al.): build a clove
     * vector from struct fields (returns), and read a field out of a passed
     * vector (args). Append-only — never reorder the slots above. */
    void *(*mk_vec)(void **items, int n);
    void *(*nth_elem)(void *vec, int i);
    /* Appended for the JIT: booleans as values, and errors of a JVM class
     * (ArithmeticException for overflow and division by zero). */
    void *(*mk_bool)(int b);
    void (*error_cls)(const char *cls, const char *msg);
} CloveFfiApi;

static void *fa_mk_int(long long i) { return mk_int((int64_t)i); }
static void *fa_mk_double(double d) { return mk_double(d); }
static void *fa_mk_str(const char *s) { return s ? mk_str(s, strlen(s)) : NIL; }  /* NULL => nil */
static void *fa_nil(void) { return NIL; }
/* Strict on purpose: as_int coerces at Clojure index positions, but a
 * JIT-compiled ^long function handed 2.5 must not quietly compute on 2 --
 * its interpreted twin would return a double. Reject instead. */
static long long fa_as_int(void *v) {
    Clove *c = (Clove *)v; int64_t i;
    if (!int_value(c, &i))
        clove_error("ffi: expected an integer, got %s", val_desc(c));
    return (long long)i;
}
static double fa_as_double(void *v) { return as_num((Clove *)v); }
static const char *fa_as_str(void *v) { return as_str((Clove *)v, "ffi"); }
static void *fa_nth_arg(void *args, int i) {
    return ((Clove **)args)[i];   /* glue guards its own arity */
}
static void fa_def_native(void *env, const char *name, void *(*fn)(void *, void *, int)) {
    clove_define_native((CloveEnv *)env, name, (CloveNativeFn)fn);
}
static void fa_error(const char *msg) { clove_error("%s", msg); }
static void *fa_mk_vec(void **items, int n) { return mk_vector((Clove **)items, (size_t)n); }
static void *fa_nth_elem(void *vec, int i) { return vec_nth((Clove *)vec, (size_t)i); }
static void *fa_mk_bool(int b) { return b ? TRUE : FALSE; }
static void fa_error_cls(const char *cls, const char *msg) { clove_error_cls(cls, "%s", msg); }

static CloveFfiApi ffi_api = {
    fa_mk_int, fa_mk_double, fa_mk_str, fa_nil,
    fa_as_int, fa_as_double, fa_as_str, fa_nth_arg, fa_def_native, fa_error,
    fa_mk_vec, fa_nth_elem, fa_mk_bool, fa_error_cls,
};

static Clove *prim_ffi_load(CloveEnv *env, Clove **argv, int nargs) {
    /* (ffi-load* "/path/mod.so") — dlopen + call clove_module_init. */
    char *path = as_str(argv[0], "ffi-load*");
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) clove_error("ffi-load*: %s", dlerror());
    void (*init)(void *, CloveFfiApi *) =
        (void (*)(void *, CloveFfiApi *))dlsym(h, "clove_module_init");
    if (!init) clove_error("ffi-load*: no clove_module_init in %s", path);
    init(env_root(env), &ffi_api);
    return TRUE;
}

/* ── clove source ── */

/* FFI glue generator — declare C signatures as data, compile, load:
 * (ffi/define [[:double cos [:double]] [:int getpid []]]
 *             {:headers ["math.h" "unistd.h"] :libs "-lm"}) */
static const char CLOVE_OS_SRC[] =
    "(def clove/ffi-api-decl\n"
    "  (str \"typedef struct { void*(*mk_int)(long long);\"\n"
    "       \" void*(*mk_double)(double); void*(*mk_str)(const char*);\"\n"
    "       \" void*(*nil)(void); long long(*as_int)(void*);\"\n"
    "       \" double(*as_double)(void*); const char*(*as_str)(void*);\"\n"
    "       \" void*(*nth_arg)(void*,int);\"\n"
    "       \" void(*def_native)(void*,const char*,void*(*)(void*,void*,int));\"\n"
    "       \" void(*error)(const char*);\"\n"
    "       \" void*(*mk_vec)(void**,int); void*(*nth_elem)(void*,int);\"\n"
    "       \" void*(*mk_bool)(int); void(*error_cls)(const char*,const char*);\"\n"
    "       \" } CloveFfiApi;\\n\"\n"
    "       \"static CloveFfiApi *api;\\n\"))\n"
    /* A private 0700 scratch dir per user. The FFI cache below is dlopen'd,
     * so a path shared across users in a world-writable /tmp lets anyone
     * plant a .so and get it executed in another user's process. Created
     * and ownership-checked once, then memoised. */
    "(def clove/user-tmp-dir-cache (atom nil))\n"
    "(defn clove/user-tmp-dir* []\n"
    "  (or @clove/user-tmp-dir-cache\n"
    "      (let [d (str (or (clove/env* \"TMPDIR\") \"/tmp\") \"/clove-\" (clove/getuid))]\n"
    "        (sh (str \"mkdir -p \" d \" && chmod 700 \" d))\n"
    "        (when-not (zero? (:exit (sh (str \"test -d \" d \" && test -O \" d))))\n"
    "          (throw (ex-info (str \"clove: \" d \" exists but is not a directory \"\n"
    "                               \"owned by this user; refusing to use it\") {})))\n"
    "        (reset! clove/user-tmp-dir-cache d)\n"
    "        d)))\n"
    "(defn clove/ffi-build [code libs]\n"
    ";; CLOVE_CC (same env var bundle.clj honors) overrides the glue compiler —\n"
    ";; needed e.g. under Rosetta, where plain cc emits the wrong architecture.\n"
    ";; It participates in the cache key so two arches can't share a module.\n"
    "  (let [cc (or (clove/env* \"CLOVE_CC\") \"cc\")\n"
    "        base (str (clove/user-tmp-dir*) \"/ffi4-\" (Math/abs (hash (str code libs cc))))]\n"
    /* test -O, not -f: the module is dlopen'd, so loading one this user
     * does not own would execute someone else's code in this process. */
    "    (when-not (zero? (:exit (sh (str \"test -O \" base \".so\"))))\n"
    "      (spit (str base \".c\") code)\n"
    "      (let [r (sh (str cc \" -shared -fPIC -O2 -o \" base \".so \" base \".c \" libs))]\n"
    "        (when-not (zero? (:exit r))\n"
    "          (throw (ex-info (str \"ffi: compile failed:\\n\" (:out r)) {})))))\n"
    "    (ffi-load* (str base \".so\"))))\n"
    "(defn clove/ffi-scalar-in [t expr]\n"
    "  (case t\n"
    "    :int (str \"api->as_int(\" expr \")\")\n"
    "    :double (str \"api->as_double(\" expr \")\")\n"
    "    :float (str \"(float)api->as_double(\" expr \")\")\n"
    "    :string (str \"api->as_str(\" expr \")\")\n"
    "    :pointer (str \"(void*)api->as_int(\" expr \")\")))\n"
    "(defn clove/ffi-scalar-out [t expr]\n"
    "  (case t\n"
    "    :int (str \"api->mk_int(\" expr \")\")\n"
    "    :double (str \"api->mk_double(\" expr \")\")\n"
    "    :float (str \"api->mk_double((double)(\" expr \"))\")\n"
    "    :string (str \"api->mk_str(\" expr \")\")\n"
    "    :pointer (str \"api->mk_int((long long)(\" expr \"))\")))\n"
    /* A type is a scalar keyword (:int etc.) or a struct reference (a
     * string/symbol) that keys into the :structs registry. */
    "(defn clove/ffi-ret [structs t expr]\n"
    "  (cond\n"
    "    (= t :void) (str expr \"; return api->nil();\")\n"
    "    (keyword? t) (str \"return \" (clove/ffi-scalar-out t expr) \";\")\n"
    "    :else\n"
    "    (let [fields (get structs (str t)) n (count fields)]\n"
    "      (str \"{ \" t \" _r = \" expr \"; void *_i[\" n \"]; \"\n"
    "           (str/join \" \" (map-indexed (fn [j [ft fnm]]\n"
    "                            (str \"_i[\" j \"] = \" (clove/ffi-scalar-out ft (str \"_r.\" fnm)) \";\"))\n"
    "                          fields))\n"
    "           \" return api->mk_vec(_i, \" n \"); }\"))))\n"
    "(defn clove/ffi-arg [structs t i]\n"
    "  (if (keyword? t)\n"
    "    (clove/ffi-scalar-in t (str \"api->nth_arg(args, \" i \")\"))\n"
    "    (let [fields (get structs (str t)) a (str \"api->nth_arg(args, \" i \")\")]\n"
    "      (str \"(\" t \"){\"\n"
    "           (str/join \", \" (map-indexed (fn [j [ft _]]\n"
    "                            (clove/ffi-scalar-in ft (str \"api->nth_elem(\" a \", \" j \")\")))\n"
    "                          fields))\n"
    "           \"}\"))))\n"
    "(defn clove/ffi-wrapper [structs sig]\n"
    "  (let [[ret cname argts] sig]\n"
    "    (str \"static void *w_\" cname \"(void *env, void *args, int nargs) { (void)env; \"\n"
    "         \"if (nargs < \" (count argts) \") api->error(\\\"\" cname \": too few args\\\"); \"\n"
    "         (clove/ffi-ret structs ret (str cname \"(\"\n"
    "                              (str/join \", \" (map-indexed (fn [i t] (clove/ffi-arg structs t i)) argts))\n"
    "                              \")\"))\n"
    "         \" }\\n\")))\n"
    "(defn ffi/define*\n"
    "  ([sigs] (ffi/define* sigs {}))\n"
    "  ([sigs {:keys [headers libs prefix structs] :or {headers [] libs \"\" prefix \"\" structs {}}}]\n"
    "   (let [code (str \"#define _GNU_SOURCE\\n\"\n"
    "                   (str/join \"\" (map (fn [h] (str \"#include <\" h \">\\n\")) headers))\n"
    "                   clove/ffi-api-decl\n"
    "                   (str/join \"\" (map (fn [s] (clove/ffi-wrapper structs s)) sigs))\n"
    "                   \"void clove_module_init(void *env, CloveFfiApi *a) { api = a;\\n\"\n"
    "                   (str/join \"\" (map (fn [[_ cname _]]\n"
    "                                        (str \"  api->def_native(env, \\\"\" prefix cname \"\\\", w_\" cname \");\\n\"))\n"
    "                                      sigs))\n"
    "                   \"}\\n\")]\n"
    "     (clove/ffi-build code libs))))\n"
    "(defmacro ffi/define [sigs & opts]\n"
    "  `(ffi/define* '~sigs ~@opts))\n"
    "(defn ffi/defstruct*\n"
    "  ([sname fields] (ffi/defstruct* sname fields {}))\n"
    "  ([sname fields {:keys [headers libs] :or {headers [] libs \"\"}}]\n"
    "   (let [sn (str sname)\n"
    "         pfx (str \"struct \" sn \" *p = (struct \" sn \"*)(long long)api->as_int(api->nth_arg(args,0)); \")\n"
    "         getter (fn [[t f]]\n"
    "                  (str \"static void *w_get_\" sn \"_\" f \"(void *env, void *args, int nargs) { (void)env; (void)nargs; \"\n"
    "                       pfx (clove/ffi-ret {} t (str \"p->\" f)) \" }\\n\"))\n"
    "         setter (fn [[t f]]\n"
    "                  (str \"static void *w_set_\" sn \"_\" f \"(void *env, void *args, int nargs) { (void)env; (void)nargs; \"\n"
    "                       pfx \"p->\" f \" = \" (clove/ffi-arg {} t 1) \"; return api->nil(); }\\n\"))\n"
    "         code (str \"#define _GNU_SOURCE\\n\"\n"
    "                   (str/join \"\" (map (fn [h] (str \"#include <\" h \">\\n\")) headers))\n"
    "                   \"#include <stdlib.h>\\n\"\n"
    "                   clove/ffi-api-decl\n"
    "                   \"static void *w_make_\" sn \"(void *env, void *args, int nargs) { (void)env; (void)args; (void)nargs;\"\n"
    "                   \" return api->mk_int((long long)calloc(1, sizeof(struct \" sn \"))); }\\n\"\n"
    "                   (str/join \"\" (map getter fields))\n"
    "                   (str/join \"\" (map setter (remove (fn [[t _]] (= t :string)) fields)))\n"
    "                   \"void clove_module_init(void *env, CloveFfiApi *a) { api = a;\\n\"\n"
    "                   \"  api->def_native(env, \\\"make-\" sn \"\\\", w_make_\" sn \");\\n\"\n"
    "                   (str/join \"\" (map (fn [[_ f]]\n"
    "                                        (str \"  api->def_native(env, \\\"\" sn \"-\" f \"\\\", w_get_\" sn \"_\" f \");\\n\"))\n"
    "                                      fields))\n"
    "                   (str/join \"\" (map (fn [[_ f]]\n"
    "                                        (str \"  api->def_native(env, \\\"set-\" sn \"-\" f \"!\\\", w_set_\" sn \"_\" f \");\\n\"))\n"
    "                                      (remove (fn [[t _]] (= t :string)) fields)))\n"
    "                   \"}\\n\")]\n"
    "     (clove/ffi-build code libs))))\n"
    "(defmacro ffi/defstruct [sname fields & opts]\n"
    "  `(ffi/defstruct* '~sname '~fields ~@opts))\n"
    ";; shell: (sh \"cmd string\") runs through the shell (clove's original form);\n"
    ";; (sh prog arg ...) is clojure.java.shell/sh — argv, no shell, :in :env :dir\n"
    "(def ^:dynamic clojure.java.shell/*sh-dir* nil)\n"
    "(def ^:dynamic clojure.java.shell/*sh-env* nil)\n"
    "(defn clojure.java.shell/sh [& args]\n"
    "  (let [[cmd opts] (split-with string? args)\n"
    "        opts (apply hash-map opts)\n"
    "        env (or (:env opts) clojure.java.shell/*sh-env*)\n"
    "        env (when env (into {} (map (fn [[k v]] [(if (keyword? k) (name k) (str k)) (str v)]) env)))\n"
    "        dir (or (:dir opts) clojure.java.shell/*sh-dir*)\n"
    "        r (clove/proc* (vec cmd) (:in opts) env (some-> dir str))]\n"
    "    (when (and (= 127 (:exit r)) (str/starts-with? (:err r) \"Cannot run program\"))\n"
    "      (throw (clove/ex-typed* :IOException (ex-info (str/trim (:err r)) {}))))\n"
    "    r))\n"
    "(defmacro clojure.java.shell/with-sh-dir [dir & body] `(binding [clojure.java.shell/*sh-dir* ~dir] ~@body))\n"
    "(defmacro clojure.java.shell/with-sh-env [env & body] `(binding [clojure.java.shell/*sh-env* ~env] ~@body))\n"
    "(let [native-sh sh]\n"
    "  (defn sh [& args]\n"
    "    (if (and (= 1 (count args)) (string? (first args)))\n"
    "      (native-sh (first args))\n"
    "      (apply clojure.java.shell/sh args))))\n";

static void clove_os_init(CloveEnv *e) {
    clove_define_native(e, "sh",        prim_sh);
    clove_define_native(e, "clove/sh-lines*", prim_sh_lines);
    clove_define_native(e, "clove/proc*",    prim_proc);
    clove_define_native(e, "ffi-load*", prim_ffi_load);
    clove_define_native(e, "tcp/listen", prim_tcp_listen);
    clove_define_native(e, "tcp/accept", prim_tcp_accept);
    clove_define_native(e, "tcp/recv",   prim_tcp_recv);
    clove_define_native(e, "tcp/send",   prim_tcp_send);
    clove_define_native(e, "tcp/close",  prim_tcp_close);
    clove_define_native(e, "tcp/connect", prim_tcp_connect);
    clove_define_native(e, "tcp/send-some*", prim_tcp_send_some);
    clove_eval_string(e, CLOVE_OS_SRC);
}
