/* clove.c — a small Clojure-in-C, single-file embeddable interpreter.
 *
 * Copyright (c) 2026 Alex Alemi and contributors.
 * SPDX-License-Identifier: EPL-1.0
 * Distributed under the Eclipse Public License 1.0 (see LICENSE).
 *
 * Build REPL:   cc -O2 -Wall -o clove clove.c -lm -ldl   (with os.h, compat.h, cli.h)
 * Embed:        this file alone, compiled with -DCLOVE_NO_MAIN; see the public
 *               API block below. -DCLOVE_OS and -DCLOVE_COMPAT add those layers.
 *
 * Memory: mark-and-sweep GC over block-pooled cells and environments, with
 * conservative C-stack scanning for roots (so interpreter C locals are safe
 * without explicit root registration). Embedders: call clove_set_stack_base
 * near the top of the thread's stack before evaluating, and do not hold Clove
 * pointers across evaluations unless they are reachable from the root env.
 * Assumes a downward-growing stack (x86/ARM/RISC-V).
 *
 * MAP OF THIS FILE — top-level sections, in order. Each is a banner you can
 * jump to; list them all with line numbers via
 *     grep -n '^/\* ───── ' clove.c        (major)
 *     grep -n '^/\* ── ' clove.c           (minor, within a major section)
 *
 *   Value representation ......... the Clove cell, tags, the union
 *   Environment .................. lexical frames, root bindings
 *   Forward declarations
 *   Error handling ............... ErrFrame/longjmp, clove_error, traces
 *   Coroutines ................... stackful ucontext fibers
 *   C-stack depth guard
 *   Constructors ................. mk_int/mk_str/mk_cons..., codepoint strings
 *   Symbol/keyword interning
 *   Environment (implementation)
 *   Garbage collector ............ mark/sweep, conservative stack scan
 *   Hashing
 *   HAMT persistent maps ......... + sets, public map interface
 *   Persistent vectors ........... + transients
 *   Argument validation helpers
 *   Growable string buffer
 *   Reader
 *   Evaluator .................... eval_body, destructuring, symbol resolution
 *   Bytecode VM .................. compiler + vm_run
 *   apply + tree-walking evaluator  special forms; "Exception classes" (typed catch)
 *   Printer ...................... print_to (pr/print), str_to (str), pprint
 *   Primitives ................... the natives, by family:
 *     Arbitrary-precision integers, Exact rationals, java.math.BigDecimal,
 *     arithmetic, seq library, Regex engine, exceptions, atoms, compare/sort,
 *     Sorted set/map, coercions, strings, file IO, format, math, bits, coroutine
 *     engine
 *   Public C API ................. the embedding surface
 *   Prelude ...................... core fns/macros as Clojure source
 *   Runtime init ................. native registration, later prelude tiers
 *
 * Beside it: os.h (sockets, processes, sh, FFI), compat.h (JVM host classes),
 * cli.h (REPL, line editor, nREPL server, subcommands, main).
 */

#ifndef CLOVE_NO_MAIN    /* the clove command has every layer */
#define CLOVE_OS
#define CLOVE_COMPAT
#endif

#ifdef __APPLE__
/* Must precede every system include: Darwin's ucontext.h #errors without
 * _XOPEN_SOURCE, and _DARWIN_C_SOURCE keeps the BSD surface (SO_NOSIGPIPE,
 * realpath under strict POSIX) visible alongside it. */
#define _XOPEN_SOURCE 600
#define _DARWIN_C_SOURCE
#endif
#ifdef _WIN32
#define __USE_MINGW_ANSI_STDIO 1   /* C99 printf (%zu et al.) on the mingw runtime */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602        /* Windows 8+: GetCurrentThreadStackLimits */
#endif
#endif

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>   /* INT_MAX — clamping the length delta in str_compare */
#include <setjmp.h>
#ifdef __GLIBC__
#include <malloc.h>      /* malloc_trim — hand freed heap back after a big drop */
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten.h>        /* scan_registers + exports (clove notebook -S) */
#include <emscripten/stack.h>
#endif
#include <math.h>
#include <time.h>
#include <unistd.h>      /* isatty, close — REPL detection, tcp primitives */
#include <sys/stat.h>    /* stat — file mtimes (clerk file watching) */
#include <signal.h>      /* SIGINT/SIGTERM — watch-mode child exit checks */
#ifndef _WIN32
#include <sys/ioctl.h>   /* TIOCGWINSZ — REPL pretty-print width */
#endif
#include <dirent.h>      /* opendir — directory walking (clerk dir mode) */
#ifdef _WIN32
/* ── Windows portability shims ──
 * mingw-w64 ships unistd/sys/stat/dirent, but not the BSD sockets, poll,
 * setrlimit, or dlopen families. Map them onto winsock2 and the Win32
 * loader so the whole file compiles; features that can't be emulated
 * cheaply (nREPL fd-as-socket, raw-mode line editor) degrade at their
 * call sites. The shims os.h needs are in os.h. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>    /* WSAPoll, inet_pton */
#include <windows.h>     /* LoadLibraryA / GetProcAddress for ffi-load* */
#undef TRUE              /* windows.h defines these as 1/0; clove uses them */
#undef FALSE             /* as the names of its boolean singleton globals  */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   /* no SIGPIPE on Windows; nothing to suppress */
#endif
typedef unsigned long nfds_t;    /* WSAPoll's nfds parameter is a ULONG */
#define poll       WSAPoll
#else
#include <sys/socket.h>  /* tcp primitives (clerk notebook server) */
#include <netinet/in.h>
#include <arpa/inet.h>   /* inet_addr — tcp/listen host binding */
#include <poll.h>
#include <sys/wait.h>     /* waitpid — clove/proc* (clojure.java.shell/sh) */
#include <fcntl.h>        /* O_NONBLOCK on the child stdin pipe */
#include <sys/resource.h>  /* setrlimit — main() raises the stack ceiling */
#include <dlfcn.h>          /* dlopen — FFI module loading */
#ifndef __EMSCRIPTEN__      /* no ucontext in wasm: notebooks run without coroutines */
#include <ucontext.h>       /* makecontext/swapcontext — coroutine primitive */
#include <sys/mman.h>       /* mmap — coroutine stacks, GC cell blocks */
#define CLOVE_HAVE_CORO 1
#define CLOVE_HAVE_MMAP 1
#endif
#ifdef __APPLE__
/* mach-o/dyld.h can't be included: its enum DYLD_BOOL { FALSE, TRUE } collides
 * with clove's boolean singleton globals. Declare the one stable function. */
extern int _NSGetExecutablePath(char *buf, uint32_t *bufsize);
#define st_mtim st_mtimespec  /* Darwin spells the POSIX-2008 stat field its own way */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0      /* absent on macOS; clove_no_sigpipe covers the sockets */
#endif
#endif
#endif  /* _WIN32 */

#define CLOVE_VERSION "0.12.0"
#ifndef CLOVE_SHAREDIR
#define CLOVE_SHAREDIR "/usr/local/share/clove"
#endif

/* Interpreter output streams — swappable so the nREPL server can capture
 * println/error output into protocol messages. NULL means stdout/stderr. */
static FILE *clove_out, *clove_err;
#define COUT (clove_out ? clove_out : stdout)
#define CERR (clove_err ? clove_err : stderr)

/* ───── Value representation ─────────────────────────────────────────── */

typedef enum {
    CLOVE_NIL,
    CLOVE_BOOL,
    CLOVE_INT,
    CLOVE_DOUBLE,
    CLOVE_SYMBOL,    /* interned */
    CLOVE_KEYWORD,   /* interned, stored without leading ':' */
    CLOVE_STRING,
    CLOVE_CHAR,      /* a single character — codepoint in as.chr (immediate, no GC) */
    CLOVE_LIST,      /* singly-linked cons; CLOVE_NIL terminates */
    CLOVE_VECTOR,
    CLOVE_MAP,       /* v0: assoc-array with copy-on-write; HAMT later */
    CLOVE_FN,        /* interpreted */
    CLOVE_NATIVE,    /* C function */
    CLOVE_ATOM,      /* mutable box: (atom x), @a, swap!, reset! */
    CLOVE_LAZY,      /* lazy seq: thunk forced once, result cached */
    CLOVE_TVEC,      /* transient vector: in-place edits, finalized by persistent! */
    CLOVE_SET,       /* persistent set: a HAMT keyed by its elements (uses as.map) */
    CLOVE_HNODE,     /* internal: HAMT tree node — never user-visible */
    CLOVE_RECUR,     /* sentinel: (recur args...) — bubbles to enclosing loop */
    CLOVE_CHUNK,     /* internal: compiled bytecode for one fn arity body */
    CLOVE_CORO,      /* stackful coroutine (coro/new): own C stack + vstack segment */
    CLOVE_IARRAY,    /* mutable flat array of int64 or double: (int-array n) /
                     * (double-array n) — no per-element boxing */
    CLOVE_FREE,      /* internal: swept cell on the free list — never user-visible */
    CLOVE_EMPTY,     /* the empty list () — a distinct singleton: truthy, seq?/list?
                     * true, (= () nil) false, but seq/to_seq of it is NIL so the
                     * seq machinery and cons-traversal still terminate cleanly */
    CLOVE_BIGINT,    /* clojure.lang.BigInt: sign + base-2^32 magnitude, at ANY
                     * magnitude. CLOVE_INT is a Long, CLOVE_BIGINT a BigInt; the
                     * tag is the value's type, not a function of its size. A
                     * BigInt is sticky -- 1N stays 1N and (+ 1N 1) is 2N -- while
                     * Long arithmetic only reaches one through +' -' *' overflow.
                     * = and hash treat an in-range BigInt as its long value. */
    CLOVE_RATIO,     /* exact rational num/den (each INT or BIGINT), den>0, gcd-
                     * reduced, den!=1 (den==1 demotes to the integer) */
    CLOVE_BIGDEC,    /* java.math.BigDecimal: unscaled (INT or BIGINT) x 10^-scale.
                     * Never normalized -- 1.0M and 1.00M keep their scales, as in
                     * Java -- but = and hash compare by value (compareTo == 0) */
    CLOVE_VAR,       /* a Var: a named reference to a global binding. Derefs to the
                     * binding's current value, is IFn (calls the value), and
                     * carries {:name :ns} metadata — what (resolve sym) returns */
    CLOVE_SORTED,    /* sorted set/map: comparator-ordered. A persistent weight-
                     * balanced tree (CLOVE_TNODE root) + the comparator (NIL =
                     * default). Key identity is "cmp == 0", not =, so custom
                     * comparators collapse cmp-equal keys. O(log n) everything. */
    CLOVE_THASH,     /* transient map or set (as.map; is_set tells which) */
    CLOVE_TNODE,     /* internal: a node of a sorted collection's weight-balanced
                     * tree (Adams' tree). Holds key, val (set: val==key; map: the
                     * value), left/right subtrees, and subtree size. Not user-
                     * visible. Keep last: the GC log sizes its histogram by it. */
} CloveTag;

typedef struct Clove Clove;
typedef struct CloveEnv CloveEnv;
typedef struct Binding Binding;
typedef Clove *(*CloveNativeFn)(CloveEnv *env, Clove **argv, int nargs);

struct Clove {
    CloveTag tag;
    uint8_t gcmark;
    Clove *meta;     /* metadata map or NULL; ignored by equality/hash */
    union {
        bool b;
        int64_t i;
        int32_t chr;    /* CLOVE_CHAR codepoint */
        double d;
        const char *sym;
        /* Wider view of the same symbol cell: name aliases .sym; root_cache
         * memoizes the resolved ROOT binding (stable — root def mutates). */
        struct { const char *name; Binding *root_cache; const char *home_ns;
                 bool plain; } symc;  /* plain: an unqualified, non-special, non-dot
                                       * call head — skip the dispatch cascade */
        const char *kw;
        struct { const char *name; uint32_t hash; } kwc;   /* kw + its cached clove_hash */
        char *str;
        /* aliases .str — nbytes: buffer length from mk_str; ncp: cached
         * codepoint count (STR_NCP_UNKNOWN until first asked for) */
        struct { char *data; uint32_t nbytes; uint32_t ncp;
                 /* cursor cache for non-ASCII codepoint indexing: the byte
                  * offset of codepoint cur_cp, last looked up. Sequential or
                  * near-sequential scans (nth/subs in a loop, the peg
                  * battery) become O(1)/step instead of O(i). clean: every
                  * multibyte sequence is well-formed (set with ncp), which is
                  * what makes stepping the cursor BACKWARD exact. */
                 uint32_t cur_cp, cur_byte; bool clean; } strx;
        struct { Clove *head; Clove *tail; } cons;
        /* An fn arity is a cons (params . body); info caches its dispatch
         * facts on first call (see arity_bits). Zero = not computed yet. */
        struct { Clove *params; Clove *body; uint32_t info; } arity;
        /* Persistent vector: 32-way position trie + tail of the last ≤32
         * elements. tail is owned by THIS cell (copied per derived vector);
         * tree nodes are shared CLOVE_HNODE cells. root NULL → all in tail. */
        /* vec doubles as the transient view (CLOVE_TVEC): edit_id marks tree
         * nodes this transient owns (may mutate); alive flips off at
         * persistent!. Transient tails are full 32-cap chunk buffers. */
        /* A subvec is a slice of a backing vector: root/shift/tail are the
         * backing's (tail copied), bcount its count, off the slice start;
         * count is the slice length. bcount == 0 marks a plain vector. Only
         * vec_nth reads a slice; edits flatten it first, except conj and
         * vec_push_front. */
        struct { Clove *root; Clove **tail; uint32_t count; uint32_t edit_id;
                 uint8_t shift; uint8_t taillen; bool alive;
                 uint32_t off, bcount; } vec;
        /* HAMT persistent map: root tree node (NULL when empty) + entry count */
        /* lit_order is set only on a map LITERAL as read: the reader's
         * original (k1 v1 k2 v2 ...) form list, kept so eval can evaluate
         * entries in source order (a HAMT has none). NULL on every map built
         * at runtime -- map_assoc allocates a fresh zeroed cell. */
        /* order: a small map's k0 v0 k1 v1 ... vector (root NULL). A big
         * map (root set) maps key -> an entry cell (a CLOVE_TNODE: key, val,
         * size = insertion stamp, 0 .. count+dead-1); dissoc leaves a gap in
         * the stamps (dead counts them) until compaction.
         * CLOVE_THASH (a transient map or set) uses the same fields: edit_id
         * marks the nodes and entries it owns, alive flips off at persistent!. */
        struct { Clove *root; Clove *lit_order; Clove *order; uint32_t count; uint32_t dead;
                 uint32_t edit_id; bool alive; bool is_set; } map;
        /* sorted set/map: root of a weight-balanced tree (NIL when empty); cmp is
         * the comparator fn (NIL = default cmp_values). */
        struct { Clove *root; Clove *cmp; bool is_map; } sorted;
        /* a weight-balanced tree node: left/right subtrees, the comparison key,
         * its value (set: == key; map: the value), and subtree node count.
         * Also a hash map's entry cell; edit is the transient that owns it. */
        struct { Clove *left; Clove *right; Clove *key; Clove *val; uint32_t size; uint32_t edit; } tnode;
        /* HAMT node. kids interleaves [k1,v1,k2,v2...]; k==NULL → v is a
         * subnode. Collision nodes hold same-hash entries linearly. An array
         * node (a dense level, Clojure's ArrayNode) has 32 kids indexed by
         * hash fragment, each a subnode or NULL; bitmap marks the used ones. */
        struct { Clove **kids; uint32_t bitmap; uint32_t chash; uint16_t nkids;
                 bool collision; bool array; uint32_t edit_id; } hnode;
        /* arities: list of (params-list . body-list) pairs; dispatch by argc */
        struct { Clove *arities; CloveEnv *env; bool is_macro; } fn;
        CloveNativeFn native;
        struct { Clove *value; Clove *watches; Clove *validator; } atom;  /* watches: {key fn} or NIL; validator: fn or NIL */
        /* CLOVE_BIGINT: mag is n little-endian base-2^32 limbs, mag[n-1] != 0;
         * sign in {-1,+1}, or sign 0 with n 0 for 0N (mag still allocated). */
        struct { int sign; uint32_t n; uint32_t *mag; } big;
        struct { Clove *num; Clove *den; } ratio;   /* CLOVE_RATIO */
        struct { Clove *u; int64_t s; } bigdec;     /* CLOVE_BIGDEC: u * 10^-s */
        struct { const char *name; } var;          /* CLOVE_VAR: canonical binding name */
        /* A thunk that is a vector is not called: forcing yields the next
         * chunk of its elements from index vidx (vec_seq_from). A thunk that
         * is a CLOVE_TNODE is a sorted-collection iterator whose node stack
         * is `state` (sorted_iter_chunk). */
        struct { Clove *thunk; Clove *cached; bool done; Clove *state; uint32_t vidx; } lazy;
        /* recur sentinel: up to 3 values inline (covers real loops);
         * wider recurs spill to a heap array stored in iv[0]. */
        struct { Clove *iv[3]; uint8_t n; bool spill; } recur;
        struct { uint32_t *code; Clove **consts;
                 uint32_t ncode; uint16_t nconst;
                 bool leaf; } chunk;   /* leaf: see vm_chunk_leaf */
        struct Coro *coro;   /* CLOVE_CORO: heap-allocated coroutine state */
        /* CLOVE_IARRAY: cell-owned flat buffer (freed on sweep); no GC children.
         * dbl=true marks a double-array: the same 8-byte slots hold IEEE bit
         * patterns instead of integers. Same element size, same allocation and
         * sweep path, and still nothing for the GC to trace -- only the read
         * and write ends need to know which kind it is. */
        struct { int64_t *data; uint32_t n; bool dbl; bool bytes; } iarr;  /* bytes: a byte-array (int64 slots, values wrapped to -128..127) */
    } as;
};

/* ───── Environment (lexical scope, linked frames) ───────────────────── */

struct Binding {
    const char *name;   /* interned symbol pointer — compare by == */
    Clove *value;
    struct Binding *next;
};

/* Non-root envs bind into inline slots first (fn params, let locals) —
 * one Binding allocation per param was ~18% of hot-loop runtime. The
 * ROOT env never uses slots: root Binding* must stay stable for the
 * per-symbol root_cache, and def mutates bindings in place. */
#define ENV_SLOTS 4
struct CloveEnv {
    Binding *bindings;  /* overflow chain — and ALL root bindings */
    CloveEnv *parent;    /* doubles as the free-list next pointer when swept */
    uint8_t gcmark;
    uint8_t gcfree;
    uint8_t nslots;
    uint8_t captured;   /* a closure holds (a descendant of) this frame:
                         * VOP_REBIND must not mutate its slots in place */
    uint8_t onstack;    /* a leaf call's frame, in apply's C frame: not in an
                         * env block, never referenced once the call returns */
    const char *sname[ENV_SLOTS];
    Clove *sval[ENV_SLOTS];
};

/* ───── Forward declarations ─────────────────────────────────────────── */

static Clove *eval(CloveEnv *env, Clove *form);
static Clove *read_form(const char **src);
static void print(Clove *v);
static const char *intern(const char *s, size_t n);
static const char *intern_qual(const char *ns, const char *nm);
static const char *intern_qual_n(const char *ns, size_t nl, const char *nm, size_t ml);
static bool clove_eq(Clove *a, Clove *b);
static bool map_find(Clove *m, Clove *key, Clove **out);
static double as_num(Clove *v);
static Clove *iarr_get(Clove *a, int64_t i);
static Clove *prim_get(CloveEnv *env, Clove **argv, int nargs);
static void iarr_set(Clove *a, int64_t i, Clove *v, const char *what);
static Clove *big_from_decimal(const char *s);
static Clove *to_bigint(Clove *v);
static bool int_value(Clove *v, int64_t *out);
static char *big_to_decimal(Clove *v);
static void big_divmod(Clove *A, Clove *B, Clove **Q, Clove **R);
static bool big_is_zero(Clove *A);
static Clove *big_addsub(Clove *A, Clove *B, int sub);
static Clove *big_mul(Clove *A, Clove *B);
static Clove *bd_parse(const char *t, size_t n);
static Clove *make_ratio(Clove *num, Clove *den);
static Clove *to_seq(Clove *v);
static Clove *seq1(Clove *v);
static Clove *sorted_iter_chunk(Clove *it, Clove *stack);
static Clove *sorted_seq(Clove *coll, bool rev);
static Clove *seq1_slot(Clove **slot);
static inline Clove *apply(CloveEnv *env, Clove *fn, Clove **argv, int nargs);
static Clove *sorted_entry_list(Clove *coll);
static bool sorted_get(CloveEnv *env, Clove *coll, Clove *key, Clove **out);
static Clove *sorted_put(CloveEnv *env, Clove *coll, Clove *key, Clove *val);
static Clove *sorted_remove(CloveEnv *env, Clove *coll, Clove *key);
static bool sorted_contains(CloveEnv *env, Clove *coll, Clove *key);
static uint32_t sorted_count(Clove *coll);
static Clove *mk_map_entry(Clove *k, Clove *v);
static Clove *prim_conj(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_assoc(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_dissoc(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_disj(CloveEnv *env, Clove **argv, int nargs);
/* GC-rooted value stack: call arguments live here (heap argv buffers would
 * be invisible to the conservative stack scan). Frames push, call, restore. */
#define VSTACK_CAP (1u << 20)
static Clove **vstack;
static size_t vsp;
static size_t vstack_cap = VSTACK_CAP;   /* swapped to the active coro's cap */
static void vpush(Clove *v);
void clove_define_native(CloveEnv *env, const char *name, CloveNativeFn fn);
/* Namespace aliases for the flat-global model: (require '[x.y :as m])
 * registers "m"; on lookup miss, m/foo retries as bare foo. */
#define MAX_ALIASES 8192
static const char *alias_table[MAX_ALIASES];   /* alias prefix */
static const char *alias_ns[MAX_ALIASES];      /* full namespace it names */
static const char *alias_owner[MAX_ALIASES];   /* ns that registered it (per-ns
                                                * aliases): NULL = REPL/global */
static int n_aliases;
/* Resolve an alias prefix to its target ns, preferring the one registered in the
 * referencing symbol's OWN namespace (home_ns) — so a macro defined in ns A whose
 * body says c/foo finds A's `c`, not some other ns's `c` from the flat table.
 * Falls back to any-owner so REPL/global aliases still work. */
static const char *alias_lookup(const char *prefix, const char *home_ns) {
    if (home_ns)
        for (int i = 0; i < n_aliases; i++)
            if (alias_table[i] == prefix && alias_owner[i] == home_ns) return alias_ns[i];
    for (int i = 0; i < n_aliases; i++)
        if (alias_table[i] == prefix) return alias_ns[i];
    return NULL;
}

/* Symbol-level refer aliases: (require '[x.y :refer [v]]) inside (ns a.b)
 * registers "a.b/v" -> "x.y/v" so all referrers resolve to the ONE source
 * global. Unlike a value copy, this preserves shared identity — essential for
 * a dynamic var that one ns `binding`s and another reads. */
#define MAX_REFERS 4096
static const char *refer_from[MAX_REFERS];     /* "<referring-ns>/name" */
static const char *refer_to[MAX_REFERS];       /* "<source-ns>/name"    */
static int n_refers;

/* The namespace-object layer over the flat-global model: every ns entered
 * via (ns ..)/in-ns/require/create-ns is recorded here — find-ns/all-ns
 * consult it, and *ns* tracks the current one (as a SYMBOL: clove has no
 * Namespace type, and (str *ns*)/(ns-name *ns*) are what code relies on). */
#define MAX_NAMESPACES 1024
static const char *ns_registry[MAX_NAMESPACES];  /* interned ns names */
static int n_namespaces;
static void register_ns(const char *ns) {
    if (!ns) return;
    for (int i = 0; i < n_namespaces; i++)
        if (ns_registry[i] == ns) return;
    if (n_namespaces < MAX_NAMESPACES) ns_registry[n_namespaces++] = ns;
}

/* Private defs: (def ^:private x ..) / defn- record their QUALIFIED name;
 * resolving one from a foreign namespace is refused (root_find public_only).
 * Var access (#'a/x, resolve) stays open, like Clojure's @#'a/x escape. */
#define MAX_PRIVATE_DEFS 8192
static const char *private_defs[MAX_PRIVATE_DEFS];  /* interned "ns/name" */
static int n_private_defs;
static bool is_private_def(const char *qual) {
    for (int i = 0; i < n_private_defs; i++)
        if (private_defs[i] == qual) return true;
    return false;
}
static void mark_private_def(const char *qual, bool priv) {
    for (int i = 0; i < n_private_defs; i++)
        if (private_defs[i] == qual) {
            if (!priv) private_defs[i] = private_defs[--n_private_defs];
            return;
        }
    if (priv && n_private_defs < MAX_PRIVATE_DEFS)
        private_defs[n_private_defs++] = qual;
}

/* ── Documentation registry ──
 * Docstrings keyed by the stored (interned) binding name — the same key
 * root_find returns, so lookup follows exactly the resolution the symbol
 * itself gets. Interactive feature: a growable linear array is plenty.
 * Strings are copied (a docstring cell's buffer dies with the cell). */
typedef struct { const char *name; char *doc; char *args; } DocEntry;
static DocEntry *doc_entries;
static int n_docs, cap_docs;
static void *xmalloc(size_t n);
static char *xstrdup_(const char *s) {
    size_t len = strlen(s);
    char *copy = xmalloc(len + 1);
    memcpy(copy, s, len + 1);
    return copy;
}
/* args: printed arglists like "([coll] [coll x & xs])", or NULL — gives doc
 * output and (meta (var f)) signatures for NATIVES, whose fn cells carry no
 * arity forms to reflect on. */
static void doc_put(const char *name, const char *doc, const char *args) {
    char *copy = xstrdup_(doc);
    char *acopy = args ? xstrdup_(args) : NULL;
    for (int i = 0; i < n_docs; i++)
        if (doc_entries[i].name == name) {
            free(doc_entries[i].doc);
            doc_entries[i].doc = copy;
            if (acopy) { free(doc_entries[i].args); doc_entries[i].args = acopy; }
            return;
        }
    if (n_docs == cap_docs) {
        cap_docs = cap_docs ? cap_docs * 2 : 256;
        DocEntry *grown = realloc(doc_entries, sizeof(DocEntry) * cap_docs);
        if (!grown) { free(copy); free(acopy); return; }   /* docs are best-effort */
        doc_entries = grown;
    }
    doc_entries[n_docs].name = name;
    doc_entries[n_docs].doc = copy;
    doc_entries[n_docs].args = acopy;
    n_docs++;
}
static const char *doc_get(const char *name) {
    for (int i = 0; i < n_docs; i++)
        if (doc_entries[i].name == name) return doc_entries[i].doc;
    return NULL;
}
static const char *doc_args_get(const char *name) {
    for (int i = 0; i < n_docs; i++)
        if (doc_entries[i].name == name) return doc_entries[i].args;
    return NULL;
}

static Clove *cell_alloc(bool zero);
static CloveEnv *env_alloc(void);
static Clove **chunk32_alloc(void);
static void chunk32_free(Clove **p);
static void kids_free(Clove **p, uint16_t n);
static Clove *vec_cell(Clove *root, uint8_t shift, uint32_t count, Clove **tail_src, uint8_t taillen, Clove *append);
static Clove *mk_empty_vec(void);
static Clove *vec_conj1(Clove *v, Clove *x);
static Clove *vec_assoc_idx(Clove *v, size_t i, Clove *x);
static Clove **tail_alloc(uint8_t n);
static void tail_free(Clove **p, uint8_t n);
static size_t vec_len(Clove *v);
static Clove *vec_nth(Clove *v, size_t i);
static char *as_str(Clove *v, const char *what);
static Clove *file_path_of(Clove *v);
static bool is_jcoll(Clove *v);
static int64_t as_int(Clove *v, const char *what);
static Clove *NIL, *TRUE, *FALSE, *EMPTY, *EMPTY_VEC;

/* ───── Error handling ───────────────────────────────────────────────── */

/* Errors unwind to the innermost handler frame — pushed by the `try`
 * special form — or, with no try in flight, to the top-level err_jmp set by
 * the REPL/script/eval-string entry points. The exception itself is a value:
 * cur_exc when (throw x) raised it, or NULL meaning "use err_msg" for
 * interpreter-raised errors. */

/* Live VM call frames, for error traces only. A global shadow stack — NOT
 * stack-local frames linked by address: publishing a local's address would
 * make every apply() a potential writer to vm_run's frame and deoptimize
 * the dispatch loop (~4% on call-heavy code). Each vm_run claims slot
 * vm_tsp (recording only the first VM_TRACE_MAX levels); VOP_CALL/VOP_EVAL
 * store the code index of the in-flight call into that private slot, and
 * trace_snapshot decodes the call-site form (with its :line/:col meta) from
 * the chunk's const pool at throw time. `esp` is eval_sp at vm_run entry:
 * it interleaves these frames with the tree-walker's eval_stack frames. */
typedef struct VmTraceFrame {
    Clove *chunk;
    uint32_t pc;          /* index PAST the in-flight call op; 0 = none */
    int esp;
} VmTraceFrame;
#define VM_TRACE_MAX 256
static VmTraceFrame vm_trace[VM_TRACE_MAX];
static int vm_tsp;        /* live VM frame depth (can exceed VM_TRACE_MAX) */

typedef struct ErrFrame { jmp_buf jb; struct ErrFrame *prev; size_t vsp_save; int esp_save;
                          int vm_tsp_save;
                          /* reader state: a throw mid-load must not leave the
                           * host file's line/file tracking pointing into the
                           * nested source (stale :file/:line meta on every
                           * later form) */
                          int rd_line_save; const char *rd_start_save;
                          Clove *rd_file_save;
                          /* current namespace: macro_expand1 switches it to the
                           * call site's home ns; a throw mid-expansion must not
                           * leave the caller in the library's namespace */
                          const char *ns_save; Clove *nsvar_save; } ErrFrame;
#define EVAL_STACK_MAX 4096
static Clove *eval_stack[EVAL_STACK_MAX];
static int eval_sp;
/* Call-site form of an in-flight VOP_TAILCALL sentinel. Set by the VM just
 * before it returns the sentinel (only VOP_RET runs in between), consumed by
 * the trampoline that dispatches it — an airtight handoff, so a single slot
 * suffices. Lets tail-call trace frames carry the source form without
 * growing the pooled recur cell. */
static Clove *g_tc_form;
static Clove *rd_file_cell;   /* display name of the file being read (one string
                              * cell per load, shared by every form's :file
                              * meta); NULL = unnamed source. GC-rooted. */
static int rd_line;                 /* 1-based; 0 = no tracking */
static const char *rd_line_start;   /* for column computation */
static char err_trace[1536];
static char err_file[1024];         /* :file of the innermost located frame ("" = none) */
/* Ctrl-C during a REPL evaluation: the SIGINT handler sets this; eval() and
 * VOP_CALL raise a catchable "interrupted" error at the next call boundary.
 * Only the REPL installs the handler — scripts keep default-die semantics
 * (clove watch relies on WIFSIGNALED to stop its loop). */
static volatile sig_atomic_t g_interrupt;
static void clove_on_sigint(int sig) { (void)sig; g_interrupt = 1; }
#ifdef _WIN32
static BOOL WINAPI clove_ctrl_handler(DWORD t) {
    /* 1/0, not TRUE/FALSE: those names are clove's boolean singletons here */
    if (t == CTRL_C_EVENT) { g_interrupt = 1; return 1; }
    return 0;   /* CTRL_BREAK etc: default handling */
}

#endif
static const char *err_src_text;   /* retained main-script source */
static const char *err_src_name;   /* its display name */
static long long err_line = -1;    /* innermost located frame at raise */
static const char *err_token;      /* offending symbol, when known */
static long long err_col = -1;
static ErrFrame *err_top;
static jmp_buf err_jmp;
/* The message of a message-style error in flight. Heap-grown to fit: a fixed
 * buffer silently cut long messages (a 300-char symbol name) at 255 chars. */
static char *err_msg = "";
static size_t err_msg_cap;
static void err_msg_vset(const char *fmt, va_list ap) {
    va_list ap2; va_copy(ap2, ap);
    int n = vsnprintf(err_msg_cap ? err_msg : NULL, err_msg_cap, fmt, ap2);
    va_end(ap2);
    if (n < 0) n = 0;
    if ((size_t)n >= err_msg_cap) {
        size_t cap = (size_t)n + 1 < 256 ? 256 : (size_t)n + 1;
        char *m = malloc(cap);
        if (!m) { err_msg = "out of memory"; err_msg_cap = 0; return; }
        if (err_msg_cap) free(err_msg);
        err_msg = m; err_msg_cap = cap;
        vsnprintf(err_msg, err_msg_cap, fmt, ap);
    }
}
static void err_msg_set(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    err_msg_vset(fmt, ap);
    va_end(ap);
}
static Clove *cur_exc;   /* exception value in flight; a GC root */
/* Class of a message-style error in flight: a simple JVM class name such as
 * "ArithmeticException" (set by clove_error_cls), or NULL for the untyped
 * majority raised through plain clove_error. See "Exception classes" below. */
static const char *err_class;

/* ───── Coroutines (stackful, ucontext-backed) ───────────────────────────
 * A Coro owns its own C stack; the interpreter runs on it normally (eval
 * recurses), and coro/yield does a swapcontext back to whoever resumed it.
 * Single-threaded + cooperative, so no locks. The fiddly parts are all about
 * the GC and the few interpreter globals that are really "per execution":
 *   - each coro has its OWN value stack (a stable array). The interpreter
 *     caches absolute pointers into the active vstack (argv = &vstack[base]),
 *     so a coro must always resume onto the SAME array — sharing one vstack and
 *     relocating operands broke those pointers (only when a yield happened deep
 *     in nested calls). We swap the global vstack/vsp/vstack_cap on every switch.
 *   - err_top / cur_exc / eval_sp are saved/restored per switch; each coro
 *     installs its own base ErrFrame so a throw never longjmps across stacks.
 *   - the conservative GC scans each reachable suspended coro's live C-stack
 *     range + its saved register blob (the ucontext) + its own vstack. */
#ifdef CLOVE_HAVE_CORO
typedef enum { CORO_NEW, CORO_SUSPENDED, CORO_RUNNING, CORO_NORMAL, CORO_DEAD } CoroStatus;
typedef struct Coro {
    Clove *self;            /* the CLOVE_CORO cell wrapping this (GC back-ref) */
    Clove *thunk;           /* zero-arg fn run by the body (GC root) */
    Clove *xfer;            /* value handed across resume/yield (GC root) */
    Clove *error;           /* value of an uncaught throw, else NULL (GC root) */
    ucontext_t ctx;        /* machine context saved while suspended */
    char *stack;           /* usable stack (low address); NULL once freed */
    size_t stack_size;
    char *stack_map;       /* mmap base (guard page below stack), or NULL
                            * when the stack came from malloc */
    char *stack_top;       /* stack + stack_size (high address) */
    void *saved_sp;        /* approx SP at last switch-away — GC scan low bound */
    CoroStatus status;
    struct Coro *resumer;  /* who resumed us; NULL = resumed by main */
    /* Each coro has its OWN value stack — a stable allocation. The interpreter
     * caches absolute pointers into the active vstack (argv = &vstack[base]),
     * so a coro must always resume onto the SAME array; sharing one vstack and
     * relocating segments broke those pointers. We swap the global vstack/vsp/
     * vstack_cap to the active coro's on every context switch. */
    Clove **s_vstack;       /* the coro's vstack array (saved globals while away) */
    size_t s_vsp;
    size_t s_vstack_cap;
    ErrFrame *s_err_top;   /* saved err_top while suspended */
    Clove *s_cur_exc;
    int s_eval_sp;
    int s_vm_tsp;
    struct DynFrame *s_dyn; /* running: binding-frame base; suspended: own frames */
} Coro;

static Coro *coro_current;        /* NULL = main is the active context */
static ucontext_t coro_main_ctx;  /* main's context saved while a coro runs */
static void *coro_main_saved_sp;  /* main's SP at the point it entered coro-land */
/* main's execution state saved while a coro runs (see state_save/state_load) */
static ErrFrame *main_s_err_top;
static Clove *main_s_cur_exc;
static int main_s_eval_sp;
static int main_s_vm_tsp;
static Clove **main_s_vstack;
static size_t main_s_vsp;
static size_t main_s_vstack_cap;
static void coro_mark_scan(Coro *c);   /* GC: scan a coro's roots + stack */
static void coro_free_stacks(Coro *co);
#endif

#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer)
#define CLOVE_ASAN 1
void __asan_unpoison_memory_region(void const volatile *addr, size_t size);
#endif

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
static void clove_raise(void) {
#if defined(CLOVE_ASAN) && defined(CLOVE_HAVE_CORO)
    /* ASan does not know a coroutine stack's bounds, so on longjmp it skips
     * clearing the redzones of the frames being abandoned ("ignoring requested
     * __asan_handle_no_return"); frames that later reuse that memory then get
     * false reports. Clear everything below the catching frame, as ASan does
     * on the main stack. Each coro's ErrFrames live on its own stack. */
    if (coro_current && coro_current->stack) {
        char *lo = coro_current->stack, *hi = coro_current->stack_top;
        if (err_top && (char *)err_top > lo && (char *)err_top < hi) hi = (char *)err_top;
        __asan_unpoison_memory_region(lo, (size_t)(hi - lo));
    }
#endif
    if (err_top) longjmp(err_top->jb, 1);
    longjmp(err_jmp, 1);
}

static void trace_snapshot(void);

#if defined(__GNUC__) || defined(__clang__)
#ifdef __MINGW_PRINTF_FORMAT
/* mingw: the plain `printf` archetype checks against msvcrt's formats (no %zu);
 * this macro names the C99 one that matches __USE_MINGW_ANSI_STDIO. */
__attribute__((noreturn, format(__MINGW_PRINTF_FORMAT, 1, 2)))
#else
__attribute__((noreturn, format(printf, 1, 2)))
#endif
#endif
static void clove_error(const char *fmt, ...) {
    cur_exc = NULL;  /* message-style error */
    err_class = NULL;   /* untyped: any (catch Class e) but ExceptionInfo takes it */
    /* err_token persists only when the caller set it just before */
    va_list ap; va_start(ap, fmt);
    err_msg_vset(fmt, ap);
    va_end(ap);
    trace_snapshot();
    clove_raise();
}

/* clove_error with a JVM exception class attached, for the sites whose class
 * ported code actually dispatches on: (catch ArithmeticException e ...) around
 * a division, (catch IndexOutOfBoundsException e ...) around an nth. */
#if defined(__GNUC__) || defined(__clang__)
#ifdef __MINGW_PRINTF_FORMAT
__attribute__((noreturn, format(__MINGW_PRINTF_FORMAT, 2, 3)))
#else
__attribute__((noreturn, format(printf, 2, 3)))
#endif
#endif
static void clove_error_cls(const char *cls, const char *fmt, ...) {
    cur_exc = NULL;
    err_class = cls;
    va_list ap; va_start(ap, fmt);
    err_msg_vset(fmt, ap);
    va_end(ap);
    trace_snapshot();
    clove_raise();
}

/* A short human description of a value's type, for friendlier error messages
 * ("expected a number, got a keyword"). */
static const char *val_type_name(Clove *v) {
    if (v == NIL || v == NULL) return "nil";
    switch (v->tag) {
        case CLOVE_BOOL:    return "a boolean";
        case CLOVE_INT: case CLOVE_BIGINT: return "an integer";
        case CLOVE_DOUBLE:  return "a float";
        case CLOVE_RATIO:   return "a ratio";
        case CLOVE_BIGDEC:  return "a decimal";
        case CLOVE_STRING:  return "a string";
        case CLOVE_CHAR:    return "a character";
        case CLOVE_KEYWORD: return "a keyword";
        case CLOVE_SYMBOL:  return "a symbol";
        case CLOVE_LIST: case CLOVE_EMPTY: return "a list";
        case CLOVE_LAZY:    return "a lazy seq";
        case CLOVE_VECTOR:  return "a vector";
        case CLOVE_TVEC:    return "a transient vector";
        case CLOVE_THASH:   return v->as.map.is_set ? "a transient set" : "a transient map";
        case CLOVE_MAP:     return "a map";
        case CLOVE_SET:     return "a set";
        case CLOVE_SORTED:  return v->as.sorted.is_map ? "a sorted map" : "a sorted set";
        case CLOVE_FN: case CLOVE_NATIVE: return "a function";
        case CLOVE_ATOM:    return "an atom";
        case CLOVE_VAR:     return "a var";
        case CLOVE_CORO:    return "a coroutine";
        case CLOVE_IARRAY:  return v->as.iarr.dbl ? "a double-array" : v->as.iarr.bytes ? "a byte-array" : "an int-array";
        default:           return "a value";
    }
}

/* Like val_type_name but names the VALUE too when it's a scalar:
 * "a keyword: :foo" answers the question a bare type name only raises.
 * Two rotating buffers so one message can describe two values. */
static const char *val_desc(Clove *v) {
    static char bufs[2][96];
    static int which;
    if (v == NIL || v == NULL) return "nil";
    char *b = bufs[which ^= 1];
    const char *t = val_type_name(v);
    switch (v->tag) {
        case CLOVE_INT:     snprintf(b, 96, "%s: %lld", t, (long long)v->as.i); break;
        case CLOVE_DOUBLE:  snprintf(b, 96, "%s: %g", t, v->as.d); break;
        case CLOVE_KEYWORD: snprintf(b, 96, "%s: :%.60s", t, v->as.kw); break;
        case CLOVE_SYMBOL:  snprintf(b, 96, "%s: %.60s", t, v->as.sym); break;
        case CLOVE_BOOL:    snprintf(b, 96, "%s: %s", t, v->as.b ? "true" : "false"); break;
        case CLOVE_CHAR:
            if (v->as.chr >= 33 && v->as.chr < 127)
                snprintf(b, 96, "%s: \\%c", t, (char)v->as.chr);
            else return t;
            break;
        case CLOVE_STRING:
            if (v->as.strx.nbytes > 40)
                snprintf(b, 96, "%s: \"%.40s...\"", t, v->as.str);
            else
                snprintf(b, 96, "%s: \"%s\"", t, v->as.str);
            break;
        default: return t;   /* collections/fns: the type name says enough */
    }
    return b;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
static void clove_throw_value(Clove *v) {
    cur_exc = v;
    err_class = NULL;   /* a thrown value carries its class in its metadata */
    err_msg_set("uncaught exception");
    trace_snapshot();
    clove_raise();
}

/* ───── C-stack depth guard ──────────────────────────────────────────────
 * Exceptions here are setjmp/longjmp, which CANNOT recover from a real C
 * stack overflow — that's a SIGSEGV, and the process just dies. So before
 * each function application we check how much C-stack headroom is left and,
 * while there's still room to unwind, raise an ordinary catchable error
 * instead. This is what lets the nREPL / notebook report "stack overflow"
 * rather than crash on runaway recursion. It matters most for csp
 * coroutines: each go block runs on a fixed CORO_STACK_SIZE (1 MiB) C stack,
 * far smaller than the main thread's (which main() raises toward 1 GiB), so
 * the value-stack cap — a proxy for depth tuned to the main stack — never
 * trips before the coro's real C stack is exhausted. */
#define STACK_SAFETY_MARGIN (96u * 1024)   /* keep this much headroom free */
static const char *main_stack_floor;       /* lowest safe SP on the main stack */

static void stack_floor_init(const char *base) {
#ifdef __EMSCRIPTEN__
    /* The shadow stack's exact bounds. The engine's own call stack is a
     * separate limit the guard can't see (see "clove notebook -S" in PLAN). */
    (void)base;
    main_stack_floor = (const char *)(emscripten_stack_get_end() + STACK_SAFETY_MARGIN);
    return;
#endif
#ifdef _WIN32
    /* The PE default stack reserve is 2 MiB — far under the 8 MiB fallback
     * guess, which made the guard useless (SEGV before it tripped). Windows
     * can report the exact reserved range of this thread's stack. */
    ULONG_PTR slo, shi;
    GetCurrentThreadStackLimits(&slo, &shi);
    (void)base;
    main_stack_floor = (const char *)slo + STACK_SAFETY_MARGIN;
    return;
#endif
    size_t budget = 8u * 1024 * 1024;       /* assume 8 MiB if rlimit unknown */
#ifndef _WIN32
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY
        && rl.rlim_cur > STACK_SAFETY_MARGIN)
        budget = (size_t)rl.rlim_cur;
#endif
    /* Integer math, not pointer math: base - budget points far outside the
     * anchor object, which is UB as a char* expression (and -Warray-bounds
     * flags it under mingw's inliner). Addresses as uintptr_t are fine. */
    main_stack_floor = (const char *)((uintptr_t)base - budget + STACK_SAFETY_MARGIN);
}

static const char *stack_floor(void) {
#ifdef CLOVE_HAVE_CORO
    if (coro_current)                       /* coro: stack is [stack, stack_top) */
        return coro_current->stack + STACK_SAFETY_MARGIN;
#endif
    return main_stack_floor;
}

/* Stack scrubbing has to reach every word: under ASan, the scrub's own
 * buffer would otherwise get redzones, which it never writes. */
#if defined(__GNUC__) || defined(__clang__)
#define CLOVE_NO_ASAN __attribute__((no_sanitize_address))
#else
#define CLOVE_NO_ASAN
#endif

/* The deepest stack address the evaluator has reached since the last
 * stack_scrub_to: everything between it and a caller's frame is what
 * calls that returned left behind. */
static uintptr_t stack_low;   /* an address, not a pointer: never a root */

static inline void stack_note(const char *sp) {
    uintptr_t a = (uintptr_t)sp;
    if (a < stack_low || !stack_low) stack_low = a;
}

/* Zero the stack below the caller down to stack_low. A later frame that
 * reserves a slot and never writes it would show the conservative scan
 * whatever an earlier call left there (a vector built in a `loop` and
 * since dropped, the coll a returned call bound in its frame) for as long
 * as that frame lives. Only the part dirtied since the last scrub is
 * cleared, plus a margin for natives, which don't note their depth.
 * `at` is an address in the caller's frame: after this, stack_low sits
 * there, so the same caller scrubs again only once something it calls
 * has run deeper. */
static __attribute__((noinline)) CLOVE_NO_ASAN void stack_scrub_to(uintptr_t at) {
    char probe;
    uintptr_t here = (uintptr_t)&probe, low = stack_low, floor = (uintptr_t)stack_floor();
    stack_low = at;
    if (!low || low > here) low = here;
    if (floor && low < floor) low = floor;
    size_t n = (size_t)(here - low) + 1024;
    if (n > 65536) n = 65536;
    char *buf = __builtin_alloca(n);
    memset(buf, 0, n);
    __asm__ __volatile__("" : : "r"(buf) : "memory");   /* keep the stores */
}

/* Scrub if anything ran below `at` since the last scrub. */
#define STACK_SCRUB_HERE() do { char sp_probe_; uintptr_t at_ = (uintptr_t)&sp_probe_; \
        __asm__ __volatile__("" : : "r"(&sp_probe_) : "memory"); \
        if (stack_low < at_) stack_scrub_to(at_); } while (0)

static void clove_check_stack(void) {
    char probe;
    const char *sp = &probe;               /* approximate current stack pointer */
    const char *floor = stack_floor();
    stack_note(sp);
    if (floor && sp < floor)
        clove_error_cls("StackOverflowError", "stack overflow — usually deep non-tail recursion: "
                   "use loop/recur (or reduce) instead of self-calls that grow the stack");
}

static void vpush(Clove *v) {
    if (vsp >= vstack_cap)
        clove_error_cls("StackOverflowError", "value stack overflow — usually deep non-tail recursion: "
                   "use loop/recur (or reduce) instead of self-calls that grow the stack");
    vstack[vsp++] = v;
}

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p) clove_error("out of memory");
    return p;
}
static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);   /* old block survives an OOM longjmp */
    if (!q) { free(p); clove_error("out of memory"); }
    return q;
}

/* ───── Constructors ─────────────────────────────────────────────────── */

static Clove *alloc(CloveTag t) {
    Clove *v = cell_alloc(t != CLOVE_INT && t != CLOVE_DOUBLE && t != CLOVE_CHAR);
    v->tag = t;
    return v;
}

/* Small ints are preallocated outside the GC pools (immortal, childless,
 * never swept) — loop counters and small arithmetic allocate nothing. */
#define SMALLINT_MIN (-128)
#define SMALLINT_MAX 1023
static Clove smallints[SMALLINT_MAX - SMALLINT_MIN + 1];

static Clove *mk_int(int64_t i) {
    if (i >= SMALLINT_MIN && i <= SMALLINT_MAX) return &smallints[i - SMALLINT_MIN];
    Clove *v = alloc(CLOVE_INT);
    v->as.i = i;
    return v;
}
static Clove *mk_double(double d)     { Clove *v = alloc(CLOVE_DOUBLE); v->as.d = d; return v; }
/* Byte-valued chars (0..255) are preallocated and immortal — string seqs
 * (which yield one char per byte) then allocate nothing. */
static Clove smallchars[256];
static Clove *mk_char(int32_t cp) {
    if (cp >= 0 && cp < 256) return &smallchars[cp];
    Clove *v = alloc(CLOVE_CHAR);
    v->as.chr = cp;
    return v;
}
static Clove *mk_bool(bool b)         { return b ? TRUE : FALSE; }
static const char *cur_reader_ns;   /* set while require loads a library */
static Binding *g_ns_binding;       /* the *ns* var's root binding, once seen (ErrFrame restore) */
static Clove *mk_sym(const char *s) {
    Clove *v = alloc(CLOVE_SYMBOL);
    v->as.sym = s;
    v->as.symc.home_ns = cur_reader_ns;  /* NULL outside library loads */
    return v;
}
/* Keyword CELLS are interned too (like Clojure): one immortal cell per
 * name, allocated outside the GC pools — so (identical? :a :a) holds and
 * keyword-heavy code allocates nothing per read. */
typedef struct KwNode { const char *name; Clove *cell; struct KwNode *next; } KwNode;
static KwNode **kw_table;               /* kw_cap buckets, doubled at load 1 */
static size_t kw_cap, kw_n;

static size_t kw_slot(const char *s, size_t cap) {
    uint64_t x = (uint64_t)(uintptr_t)s;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (size_t)x & (cap - 1);
}

static uint32_t fnv1a(const char *s, size_t n);
static Clove *mk_kw(const char *s) {   /* s is already interned */
    if (kw_table)
        for (KwNode *n = kw_table[kw_slot(s, kw_cap)]; n; n = n->next)
            if (n->name == s) return n->cell;
    if (kw_n >= kw_cap) {               /* grow (or create) and rehash */
        size_t ncap = kw_cap ? kw_cap * 2 : 1024;
        KwNode **nt = calloc(ncap, sizeof *nt);
        if (!nt) clove_error("out of memory");
        for (size_t i = 0; i < kw_cap; i++)
            for (KwNode *n = kw_table[i], *next; n; n = next) {
                next = n->next;
                size_t h = kw_slot(n->name, ncap);
                n->next = nt[h]; nt[h] = n;
            }
        free(kw_table);
        kw_table = nt; kw_cap = ncap;
    }
    Clove *v = xmalloc(sizeof *v);     /* immortal: never in a pool, never swept */
    memset(v, 0, sizeof *v);
    v->tag = CLOVE_KEYWORD;
    v->gcmark = 1;
    v->as.kw = s;
    v->as.kwc.hash = fnv1a(s, strlen(s)) ^ 0x517cc1b7u;
    KwNode *n = xmalloc(sizeof *n);
    size_t h = kw_slot(s, kw_cap);
    n->name = s; n->cell = v; n->next = kw_table[h];
    kw_table[h] = n;
    kw_n++;
    return v;
}
static size_t gc_extra_bytes;   /* string buffer bytes since last GC —
                                 * a 1MB string is ONE gc_allocs tick, so
                                 * string churn must trigger by bytes too
                                 * (a 17GB runaway found the gap) */

#define STR_NCP_UNKNOWN 0xFFFFFFFFu

static Clove *mk_str(const char *s, size_t n) {
    Clove *v = alloc(CLOVE_STRING);
    gc_extra_bytes += n;
    v->as.str = xmalloc(n + 1);
    memcpy(v->as.str, s, n);
    v->as.str[n] = '\0';
    v->as.strx.nbytes = (uint32_t)n;
    v->as.strx.ncp = STR_NCP_UNKNOWN;
    v->as.strx.cur_cp = v->as.strx.cur_byte = 0;
    v->as.strx.clean = false;
    return v;
}

/* ── codepoint-indexed strings ──────────────────────────────────────────
 * Storage stays UTF-8 bytes (C interop, printing, and the regex engine are
 * untouched), but count/nth/get/seq/subs/index-of speak CODEPOINTS. A
 * pure-ASCII string (ncp == nbytes) keeps O(1) indexing; multibyte strings
 * scan — they are short in practice, and ncp is computed once and cached.
 * Invalid bytes decode as themselves (latin-1 fallback), so a slurped
 * binary file still counts/indexes without crashing, one byte = one "char".
 * (Divergence from the JVM: Clojure indexes UTF-16 code units, so astral
 * chars count as 2 there and 1 here.) */
static int32_t utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    unsigned char b = s[0];
    if (b < 0x80) { *p += 1; return b; }
    if ((b & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *p += 2;
        return ((b & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((b & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *p += 3;
        return ((b & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((b & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
        (s[3] & 0xC0) == 0x80) {
        *p += 4;
        return ((b & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
               ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *p += 1;
    return b;                                /* invalid byte: latin-1 fallback */
}

static size_t str_cp_count(Clove *v) {
    if (v->as.strx.ncp != STR_NCP_UNKNOWN) return v->as.strx.ncp;
    size_t n = 0;
    bool clean = true;
    const char *p = v->as.str, *end = v->as.str + v->as.strx.nbytes;
    while (p < end) {
        const char *q = p;
        utf8_next(&p);
        /* a non-ASCII byte that decoded alone is a stray/invalid byte */
        if (p - q == 1 && (unsigned char)*q >= 0x80) clean = false;
        n++;
    }
    v->as.strx.ncp = (uint32_t)n;            /* idempotent cache; one thread */
    v->as.strx.clean = clean;
    return n;
}
static bool str_ascii(Clove *v) { return str_cp_count(v) == v->as.strx.nbytes; }

/* Byte offset of codepoint i (i <= ncp) in a non-ASCII string, moving the
 * string's cursor there. Starts from whichever of {start, cursor} is nearer;
 * walks backward from the cursor only when the string is clean UTF-8 (then
 * skipping continuation bytes lands exactly on the forward-decode boundary;
 * on dirty input a stray 0x80..0xBF byte would desync, so restart from 0). */
static size_t str_cp_seek(Clove *v, size_t i) {
    const char *s = v->as.str;
    size_t ccp = v->as.strx.cur_cp, cb = v->as.strx.cur_byte;
    if (ccp > str_cp_count(v) || cb > v->as.strx.nbytes) ccp = cb = 0;
    const char *p;
    if (i >= ccp) {
        p = s + cb;
        for (size_t k = i - ccp; k; k--) utf8_next(&p);
    } else if (v->as.strx.clean && ccp - i < i) {
        p = s + cb;
        for (size_t k = ccp - i; k; k--) {
            do p--; while (p > s && ((unsigned char)*p & 0xC0) == 0x80);
        }
    } else {
        p = s;
        for (size_t k = i; k; k--) utf8_next(&p);
    }
    v->as.strx.cur_cp = (uint32_t)i;
    v->as.strx.cur_byte = (uint32_t)(p - s);
    return (size_t)(p - s);
}
static size_t str_cp_to_byte(Clove *v, size_t i) {  /* i <= ncp */
    if (str_ascii(v)) return i;
    return str_cp_seek(v, i);
}
static int32_t str_cp_at(Clove *v, size_t i) {      /* i < ncp */
    if (str_ascii(v)) return (unsigned char)v->as.str[i];
    const char *p = v->as.str + str_cp_seek(v, i);
    return utf8_next(&p);
}
static size_t str_byte_to_cp(Clove *v, size_t off) {  /* off on a cp boundary */
    if (str_ascii(v)) return off;
    size_t n = 0;
    const char *p = v->as.str;
    if (v->as.strx.cur_byte <= off) {       /* resume from the cursor */
        n = v->as.strx.cur_cp;
        p += v->as.strx.cur_byte;
    }
    while ((size_t)(p - v->as.str) < off) { utf8_next(&p); n++; }
    v->as.strx.cur_cp = (uint32_t)n;
    v->as.strx.cur_byte = (uint32_t)off;
    return n;
}
static Clove *mk_cons(Clove *h, Clove *t) {
    Clove *v = alloc(CLOVE_LIST);
    v->as.cons.head = h;
    v->as.cons.tail = t;
    return v;
}
static Clove *mk_native(CloveNativeFn fn) {
    Clove *v = alloc(CLOVE_NATIVE);
    v->as.native = fn;
    return v;
}

static bool is_truthy(Clove *v) {
    /* Clojure: only nil and false are falsy. */
    if (v == NIL) return false;
    if (v->tag == CLOVE_BOOL && !v->as.b) return false;
    return true;
}

static size_t list_len(Clove *l) {
    size_t n = 0;
    while (l && l->tag == CLOVE_LIST) { n++; l = l->as.cons.tail; }
    return n;
}

/* ───── Symbol/keyword interning ─────────────────────────────────────── */

/* Tiny chained hash table. Pointers returned here are stable for the
 * lifetime of the interpreter, so symbol equality is pointer equality. */

#define INTERN_BUCKETS 8192   /* ~10k names after startup; power of two */
typedef struct InternNode {
    const char *str;
    struct InternNode *next;
    uint32_t hash;
    uint32_t len;
} InternNode;
static InternNode **intern_table;     /* intern_cap buckets, doubled at load 1 */
static size_t intern_cap, intern_n;

static void intern_grow(void) {
    size_t ncap = intern_cap ? intern_cap * 2 : INTERN_BUCKETS;
    InternNode **nt = calloc(ncap, sizeof *nt);
    if (!nt) { fputs("out of memory\n", stderr); exit(1); }
    for (size_t i = 0; i < intern_cap; i++)
        for (InternNode *n = intern_table[i], *next; n; n = next) {
            next = n->next;
            n->next = nt[n->hash & (ncap - 1)];
            nt[n->hash & (ncap - 1)] = n;
        }
    free(intern_table);
    intern_table = nt; intern_cap = ncap;
}

static uint32_t fnv1a(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}

static const char *intern(const char *s, size_t n) {
    if (!intern_table) intern_grow();
    uint32_t full = fnv1a(s, n), h = full & (intern_cap - 1);
    for (InternNode *node = intern_table[h]; node; node = node->next)
        if (node->hash == full && node->len == n && memcmp(node->str, s, n) == 0)
            return node->str;
    if (intern_n >= intern_cap) { intern_grow(); h = full & (intern_cap - 1); }
    intern_n++;
    char *copy = xmalloc(n + 1);
    memcpy(copy, s, n);
    copy[n] = '\0';
    InternNode *node = xmalloc(sizeof *node);
    node->str = copy;
    node->hash = full;
    node->len = (uint32_t)n;
    node->next = intern_table[h];
    intern_table[h] = node;
    return copy;
}

/* ───── Environment ──────────────────────────────────────────────────── */

static CloveEnv *env_new(CloveEnv *parent) {
    CloveEnv *e = env_alloc();  /* pooled; may trigger a GC */
    e->bindings = NULL;
    e->parent = parent;
    e->nslots = 0;
    e->captured = 0;
    e->onstack = 0;
    return e;
}

/* Find a local in ONE env frame: overflow chain first (newer than any
 * slot — sequential let rebinds shadow), then slots newest-first. */
static Binding *root_binding(CloveEnv *root, const char *name);
static inline Clove **env_local_find(CloveEnv *e, const char *name) {
    if (!e->parent) {
        Binding *b = root_binding(e, name);
        return b ? &b->value : NULL;
    }
    for (Binding *b = e->bindings; b; b = b->next)
        if (b->name == name) return &b->value;
    for (int i = (int)e->nslots - 1; i >= 0; i--)
        if (e->sname[i] == name) return &e->sval[i];
    return NULL;
}

/* Bindings are pooled like cells/envs (a fn call allocates one per param —
 * too hot for malloc). Freed bindings recycle through a free list when their
 * env is swept. binding_alloc never triggers GC (env_define runs mid-bind). */
#define BINDING_BLOCK_N 4096
typedef struct BindingBlock { struct BindingBlock *next; size_t used; Binding b[BINDING_BLOCK_N]; } BindingBlock;
static BindingBlock *binding_blocks;
static Binding *binding_freelist;

static Binding *binding_alloc(void) {
    Binding *b;
    if (binding_freelist) {
        b = binding_freelist;
        binding_freelist = b->next;
    } else {
        if (!binding_blocks || binding_blocks->used == BINDING_BLOCK_N) {
            BindingBlock *blk = malloc(sizeof *blk);
            if (!blk) clove_error("out of memory");
            blk->used = 0;
            blk->next = binding_blocks;
            binding_blocks = blk;
        }
        b = &binding_blocks->b[binding_blocks->used++];
    }
    return b;
}

/* The first root env's Bindings are also indexed by name, so a def or a
 * global lookup doesn't walk a 2,000-entry chain. Names are interned, so the
 * key is the pointer. The chain stays the source of truth for enumeration
 * and GC; the index always holds the newest Binding for a name, the one a
 * chain walk would find first. Other roots (embedders can make up to 8) fall
 * back to the walk. */
static CloveEnv *ridx_env;
static const char **ridx_key;
static Binding **ridx_val;
static size_t ridx_cap, ridx_n;

static inline size_t ridx_slot(const char *name, size_t cap) {
    uint64_t x = (uint64_t)(uintptr_t)name;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (size_t)x & (cap - 1);
}

static void ridx_put(const char *name, Binding *b) {
    if (2 * (ridx_n + 1) > ridx_cap) {
        size_t ncap = ridx_cap ? ridx_cap * 2 : 4096;
        const char **nk = calloc(ncap, sizeof *nk);
        Binding **nv = calloc(ncap, sizeof *nv);
        if (!nk || !nv) { fputs("out of memory\n", stderr); exit(1); }
        for (size_t i = 0; i < ridx_cap; i++) {
            if (!ridx_key[i]) continue;
            size_t j = ridx_slot(ridx_key[i], ncap);
            while (nk[j]) j = (j + 1) & (ncap - 1);
            nk[j] = ridx_key[i]; nv[j] = ridx_val[i];
        }
        free(ridx_key); free(ridx_val);
        ridx_key = nk; ridx_val = nv; ridx_cap = ncap;
    }
    size_t j = ridx_slot(name, ridx_cap);
    while (ridx_key[j] && ridx_key[j] != name) j = (j + 1) & (ridx_cap - 1);
    if (!ridx_key[j]) { ridx_key[j] = name; ridx_n++; }
    ridx_val[j] = b;
}

/* The newest root Binding named `name` (an interned pointer), or NULL. */
static Binding *root_binding(CloveEnv *root, const char *name) {
    if (root == ridx_env) {
        if (!ridx_cap) return NULL;
        size_t j = ridx_slot(name, ridx_cap);
        while (ridx_key[j]) {
            if (ridx_key[j] == name) return ridx_val[j];
            j = (j + 1) & (ridx_cap - 1);
        }
        return NULL;
    }
    for (Binding *b = root->bindings; b; b = b->next)
        if (b->name == name) return b;
    return NULL;
}

static void env_define(CloveEnv *env, const char *name, Clove *value) {
    if (env->parent && env->nslots < ENV_SLOTS) {  /* root: Bindings only */
        env->sname[env->nslots] = name;
        env->sval[env->nslots] = value;
        env->nslots++;
        return;
    }
    Binding *b = binding_alloc();
    b->name = name; b->value = value; b->next = env->bindings;
    env->bindings = b;
    if (env == ridx_env) ridx_put(name, b);
}

/* def/defmacro/native install: mutate an existing root binding in place
 * rather than shadowing it. This keeps root Binding pointers stable for
 * the lifetime of the interpreter, which is what makes the per-symbol
 * root_cache sound — a cached binding sees redefinitions through the
 * mutation instead of going stale. */
static const char *env_define_root(CloveEnv *root, const char *name, Clove *value) {
    /* While a library loads, its BARE defs land under "ns/name" — isolation
     * from the flat globals (and from each other). An ALREADY-qualified name
     * (e.g. (defn clove/foo ...) inside an (ns bar) file) keeps its explicit
     * namespace — Clojure semantics — so we don't double-prefix it to
     * bar/clove/foo. This is what lets a battery carry an (ns ...) header (for
     * babashka/clj compatibility) yet still define its clove-prefixed helpers
     * in place. */
    /* `/` (the division symbol) is itself a slash but is NOT namespace-qualified
     * — without this a library that redefines / (e.g. a generic-arithmetic ns
     * with :refer-clojure :exclude [/]) would clobber the global core / for
     * everyone instead of isolating it under its own ns. Returns the name the
     * binding was stored under, so def can key :private tracking on it. */
    if (cur_reader_ns && strcmp(cur_reader_ns, "user") &&
        (!strchr(name, '/') || !strcmp(name, "/"))) {
        name = intern_qual(cur_reader_ns, name);
    }
    Binding *b = root_binding(root, name);
    if (b) { b->value = value; return name; }
    env_define(root, name, value);
    return name;
}

static Clove *env_lookup_maybe(CloveEnv *env, const char *raw) {
    const char *name = intern(raw, strlen(raw));
    for (CloveEnv *e = env; e; e = e->parent) {
        Clove **p = env_local_find(e, name);
        if (p) return *p;
    }
    return NULL;
}

static Clove *vm_frame_form(VmTraceFrame *vf);   /* needs the VOP enum, defined later */

static void trace_snapshot(void) {
    err_trace[0] = '\0';
    err_file[0] = '\0';
    err_line = -1;
    err_col = -1;
    size_t off = 0;
    int shown = 0;
    /* Two frame sources, innermost first: live VM frames (vm_trace shadow
     * stack) and tree-walker frames (eval_stack). A VM frame entered after
     * eval_stack[i] was pushed has esp > i, so it is the inner one. */
    int v = (vm_tsp < VM_TRACE_MAX ? vm_tsp : VM_TRACE_MAX) - 1;
    int i = eval_sp - 1;
    while (shown < 8 && (v >= 0 || i >= 0)) {
        Clove *f;
        if (v >= 0 && vm_trace[v].esp > i) f = vm_frame_form(&vm_trace[v--]);
        else f = eval_stack[i--];
        if (f == NULL || f == NIL || f->tag != CLOVE_LIST) continue;
        const char *head = f->as.cons.head->tag == CLOVE_SYMBOL
            ? f->as.cons.head->as.sym : "...";
        long long line = -1;
        const char *file = NULL;
        if (f->meta) {
            Clove *lv;
            if (map_find(f->meta, mk_kw(intern("line", 4)), &lv) && lv->tag == CLOVE_INT)
                line = (long long)lv->as.i;
            if (map_find(f->meta, mk_kw(intern("file", 4)), &lv) && lv->tag == CLOVE_STRING)
                file = lv->as.str;
        }
        int n;
        if (line >= 0 && err_line < 0) {
            err_line = line;
            snprintf(err_file, sizeof err_file, "%s", file ? file : "");
            Clove *cv;
            if (f->meta && map_find(f->meta, mk_kw(intern("col", 3)), &cv) &&
                cv->tag == CLOVE_INT)
                err_col = (long long)cv->as.i;
        }
        /* name the file only when it isn't the main script — single-file runs
         * stay clean, cross-file frames become unambiguous */
        if (file && err_src_name && strcmp(file, err_src_name) == 0) file = NULL;
        if (line >= 0 && file)
            n = snprintf(err_trace + off, sizeof err_trace - off,
                         "  at (%s ...) %s:%lld\n", head, file, line);
        else if (line >= 0)
            n = snprintf(err_trace + off, sizeof err_trace - off,
                         "  at (%s ...) line %lld\n", head, line);
        else
            n = snprintf(err_trace + off, sizeof err_trace - off,
                         "  at (%s ...)\n", head);
        if (n < 0 || off + (size_t)n >= sizeof err_trace - 1) break;
        off += (size_t)n;
        shown++;
    }
}

static CloveEnv *env_root(CloveEnv *e) {
    while (e->parent) e = e->parent;
    return e;
}

/* ───── Garbage collector ────────────────────────────────────────────── */

/* Mark-and-sweep over two block pools (cells, envs). Roots:
 *   1. NIL/TRUE/FALSE and every registered root env (clove_new_env)
 *   2. the C stack between the current frame and gc_stack_base, scanned
 *      conservatively — any word that points into a pool block (including
 *      interior pointers) marks the containing object
 *   3. callee-saved registers, flushed onto the stack via setjmp
 * Bindings are owned by their env (freed when the env is swept); a cell's
 * interior arrays (string bytes, vector items, map keys/vals, recur vals)
 * are owned by the cell. Interned symbol text is immortal by design. */

#define CELL_BLOCK_N 8192
typedef struct CellBlock { struct CellBlock *next; size_t used; Clove cells[CELL_BLOCK_N]; } CellBlock;
static CellBlock *cell_blocks;
static Clove *cell_freelist;        /* linked through as.cons.head */
static size_t cell_nblocks;

/* Blocks are mmap'd where we can: the sweep hands empty ones back, and a
 * malloc'd block that size can stay in the C heap after free. */
static CellBlock *cell_block_new(void) {
#ifdef CLOVE_HAVE_MMAP
    void *p;
    for (;;) {
        p = mmap(NULL, sizeof(CellBlock), PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED || sizeof(void *) < 8) break;
        /* A 32-bit int stored into a stack slot that held a pointer leaves
         * (old high half << 32 | small int): a word that points just past a
         * 4 GB boundary. A block covering such addresses got cells pinned by
         * those words in ~1 run in 6 (a dropped 5M-element vector survived
         * (gc)). Leave such a mapping reserved and untouched (no RSS) so the
         * next mmap lands elsewhere. */
        uint64_t lo = (uint64_t)(uintptr_t)p, hi = lo + sizeof(CellBlock);
        if ((lo >> 32) == (hi >> 32) && (lo & 0xffffffffu) >= (1u << 20)) break;
    }
    CellBlock *b = p == MAP_FAILED ? NULL : p;
#elif defined(_WIN32)
    /* Same as above with VirtualAlloc: a malloc'd block could land across a
     * 4 GB boundary and get pinned, and free() may keep it in the C heap. */
    void *p;
    for (;;) {
        p = VirtualAlloc(NULL, sizeof(CellBlock), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p || sizeof(void *) < 8) break;
        uint64_t lo = (uint64_t)(uintptr_t)p, hi = lo + sizeof(CellBlock);
        if ((lo >> 32) == (hi >> 32) && (lo & 0xffffffffu) >= (1u << 20)) break;
        VirtualFree(p, sizeof(CellBlock), MEM_DECOMMIT);  /* keep it reserved, as above */
    }
    CellBlock *b = p;
#else
    CellBlock *b = malloc(sizeof *b);
#endif
    if (b) cell_nblocks++;
    return b;
}
static void cell_block_free(CellBlock *b) {
    cell_nblocks--;
#ifdef CLOVE_HAVE_MMAP
    munmap(b, sizeof(CellBlock));
#elif defined(_WIN32)
    VirtualFree(b, 0, MEM_RELEASE);
#else
    free(b);
#endif
}

#define ENV_BLOCK_N 1024
typedef struct EnvBlock { struct EnvBlock *next; size_t used; CloveEnv envs[ENV_BLOCK_N]; } EnvBlock;
static EnvBlock *env_blocks;
static CloveEnv *env_freelist;      /* linked through ->parent */

/* Floor on allocations between collections. Tight loops with small live
 * sets are collection-bound: at 64k this was thousands of collections on
 * AoC hot loops (~38% of runtime). ~1M cells ≈ tens of MB of slack. */
#define GC_MIN_THRESHOLD (1u << 20)
#define GC_CHURN_CAP (16u << 20)  /* adaptive floor ceiling. Raised 4M->16M
                                   * (2026-07): on an 8M-element lazy pipeline
                                   * this cut wall time 25% AND peak RSS 23% —
                                   * conservative-scan pinning keeps consumed
                                   * chain prefixes live through a collection,
                                   * so sparser collections mark/sweep that
                                   * same pinned set fewer times; the 50M
                                   * stress case was neutral on both axes. */
static size_t gc_allocs, gc_threshold = GC_MIN_THRESHOLD;
static size_t churn_floor = GC_MIN_THRESHOLD;   /* adaptive collection floor */
static size_t gc_freed_last;
/* True while a REPL prompt or an nREPL eval is driving evaluation. Guards
 * clove/exit*: taking the process down would kill the session or the server
 * out from under the user, so it unwinds with an error there instead. */
static bool clove_interactive;
static bool gc_stress;             /* CLOVE_GC_STRESS=1: collect every 512 allocs */
static bool gc_explicit;           /* this collection is a (gc) call: give memory back */
static bool gc_released = true;    /* the last collection gave memory back */
static bool gc_idling;             /* gc_explicit, but from gc_idle: keep the floor */
static void *gc_stack_base;
static CloveEnv *gc_root_envs[8];
static int gc_n_root_envs;

static void gc_mark_env(CloveEnv *e);
static void chunk_pools_trim(void);
static size_t pool_trimmed;   /* bytes freed by the trims of this sweep */

/* Marking uses an explicit worklist, not C-stack recursion: a 10k-deep
 * closure/env chain (long reduce over lazy pipelines) overflowed the C
 * stack when gc_mark recursed (found by 2017 d16). Cells are marked when
 * PUSHED, so each enters the worklist at most once. */
static Clove **mark_stack;
static size_t mark_sp, mark_cap;

static void mark_push(Clove *v) {
    if (!v || v->gcmark || v->tag == CLOVE_FREE) return;
    v->gcmark = 1;
    if (mark_sp >= mark_cap) {
        mark_cap = mark_cap ? mark_cap * 2 : 4096;
        mark_stack = realloc(mark_stack, sizeof(Clove *) * mark_cap);
        if (!mark_stack) { fputs("gc: out of memory\n", stderr); exit(1); }
    }
    mark_stack[mark_sp++] = v;
}

static void mark_env_chain(CloveEnv *e) {
    while (e && !e->gcmark && !e->gcfree) {
        e->gcmark = 1;
        for (Binding *b = e->bindings; b; b = b->next) mark_push(b->value);
        for (int i = 0; i < (int)e->nslots; i++) mark_push(e->sval[i]);
        e = e->parent;
    }
}

static void gc_drain(void) {
    char probe;
    stack_note(&probe);   /* marking leaves live-then pointers down here */
    while (mark_sp) {
        Clove *v = mark_stack[--mark_sp];
        if (v->meta) mark_push(v->meta);
        switch (v->tag) {
            case CLOVE_LIST:
                mark_push(v->as.cons.head);
                mark_push(v->as.cons.tail);
                break;
            case CLOVE_RATIO:
                mark_push(v->as.ratio.num);
                mark_push(v->as.ratio.den);
                break;
            case CLOVE_BIGDEC:
                mark_push(v->as.bigdec.u);
                break;
            case CLOVE_VECTOR:
            case CLOVE_TVEC:
                for (size_t i = 0; i < v->as.vec.taillen; i++) mark_push(v->as.vec.tail[i]);
                mark_push(v->as.vec.root);          /* NULL-safe */
                break;
            case CLOVE_MAP:
            case CLOVE_SET:
            case CLOVE_THASH:
                mark_push(v->as.map.root);          /* NULL-safe */
                mark_push(v->as.map.lit_order);     /* map literals only; NULL otherwise */
                mark_push(v->as.map.order);         /* maps only; NULL-safe */
                break;
            case CLOVE_SORTED:
                mark_push(v->as.sorted.root);
                mark_push(v->as.sorted.cmp);
                break;
            case CLOVE_TNODE:
                mark_push(v->as.tnode.left);
                mark_push(v->as.tnode.right);
                mark_push(v->as.tnode.key);
                mark_push(v->as.tnode.val);
                break;
            case CLOVE_HNODE:
                for (size_t i = 0; i < v->as.hnode.nkids; i++)
                    mark_push(v->as.hnode.kids[i]); /* NULL slots skip */
                break;
            case CLOVE_RECUR: {
                Clove **vals = v->as.recur.spill ? (Clove **)v->as.recur.iv[0] : v->as.recur.iv;
                for (size_t i = 0; i < v->as.recur.n; i++) mark_push(vals[i]);
                break;
            }
            case CLOVE_FN:
                mark_env_chain(v->as.fn.env);
                mark_push(v->as.fn.arities);
                break;
            case CLOVE_ATOM:
                mark_push(v->as.atom.value);
                mark_push(v->as.atom.watches);
                mark_push(v->as.atom.validator);
                break;
            case CLOVE_LAZY:
                mark_push(v->as.lazy.thunk);
                mark_push(v->as.lazy.cached);
                mark_push(v->as.lazy.state);
                break;
            case CLOVE_CHUNK:
                for (uint16_t i = 0; i < v->as.chunk.nconst; i++)
                    mark_push(v->as.chunk.consts[i]);
                break;
#ifdef CLOVE_HAVE_CORO
            case CLOVE_CORO:
                if (v->as.coro) coro_mark_scan(v->as.coro);
                break;
#endif
            default:
                break;
        }
    }
}

static void gc_mark(Clove *v) {
    mark_push(v);
    gc_drain();
}

static void gc_mark_env(CloveEnv *e) {
    mark_env_chain(e);
    gc_drain();
}

/* Global pool address range, refreshed at the start of each collection:
 * an O(1) reject for the conservative scan — most stack words are not
 * pool pointers, and the per-word block walk was ~13% of runtime. */
static uintptr_t gc_pool_lo = UINTPTR_MAX, gc_pool_hi;

static void gc_refresh_bounds(void) {
    gc_pool_lo = UINTPTR_MAX;
    gc_pool_hi = 0;
    for (CellBlock *b = cell_blocks; b; b = b->next) {
        uintptr_t lo = (uintptr_t)b->cells, hi = (uintptr_t)(b->cells + b->used);
        if (lo < gc_pool_lo) gc_pool_lo = lo;
        if (hi > gc_pool_hi) gc_pool_hi = hi;
    }
    for (EnvBlock *b = env_blocks; b; b = b->next) {
        uintptr_t lo = (uintptr_t)b->envs, hi = (uintptr_t)(b->envs + b->used);
        if (lo < gc_pool_lo) gc_pool_lo = lo;
        if (hi > gc_pool_hi) gc_pool_hi = hi;
    }
}

/* If w points into a pool block (interior pointers included), mark the
 * containing object. */
static void gc_mark_conservative(uintptr_t w) {
    if (w < gc_pool_lo || w >= gc_pool_hi) return;
    for (CellBlock *b = cell_blocks; b; b = b->next) {
        uintptr_t lo = (uintptr_t)b->cells, hi = (uintptr_t)(b->cells + b->used);
        if (w >= lo && w < hi) { gc_mark(&b->cells[(w - lo) / sizeof(Clove)]); return; }
    }
    for (EnvBlock *b = env_blocks; b; b = b->next) {
        uintptr_t lo = (uintptr_t)b->envs, hi = (uintptr_t)(b->envs + b->used);
        if (w >= lo && w < hi) { gc_mark_env(&b->envs[(w - lo) / sizeof(CloveEnv)]); return; }
    }
}

#ifdef CLOVE_HAVE_CORO
/* Worklist-safe variants of the conservative scan: they PUSH found objects
 * instead of gc_mark'ing (which would re-enter gc_drain). Used to scan a
 * suspended coroutine's stack from inside the drain loop. */
static void mark_cons_word(uintptr_t w) {
    if (w < gc_pool_lo || w >= gc_pool_hi) return;
    for (CellBlock *b = cell_blocks; b; b = b->next) {
        uintptr_t lo = (uintptr_t)b->cells, hi = (uintptr_t)(b->cells + b->used);
        if (w >= lo && w < hi) { mark_push(&b->cells[(w - lo) / sizeof(Clove)]); return; }
    }
    for (EnvBlock *b = env_blocks; b; b = b->next) {
        uintptr_t lo = (uintptr_t)b->envs, hi = (uintptr_t)(b->envs + b->used);
        if (w >= lo && w < hi) { mark_env_chain(&b->envs[(w - lo) / sizeof(CloveEnv)]); return; }
    }
}
static void scan_range_push(void *lo_, void *hi_) {
    uintptr_t lo = ((uintptr_t)lo_ + sizeof(uintptr_t) - 1) & ~(sizeof(uintptr_t) - 1);
    for (uintptr_t *p = (uintptr_t *)lo; (void *)p < hi_; p++) mark_cons_word(*p);
}

/* Mark a coroutine's roots. For a SUSPENDED coro we also conservatively scan
 * its live C-stack range, its saved registers (the ucontext blob), and its
 * saved vstack segment. The ACTIVE coro's live stack is scanned by gc_collect
 * with the real SP, so we skip the stack scan here for it. */
static void coro_mark_scan(Coro *c) {
    mark_push(c->thunk);
    mark_push(c->xfer);
    mark_push(c->error);
    if (c->resumer) mark_push(c->resumer->self);
    /* The active coro's vstack is the global one (scanned by gc_collect); a
     * suspended coro's operands live in its own saved vstack array. */
    if (c != coro_current && c->s_vstack)
        for (size_t i = 0; i < c->s_vsp; i++) mark_push(c->s_vstack[i]);
    if (c != coro_current &&
        (c->status == CORO_SUSPENDED || c->status == CORO_NORMAL) &&
        c->saved_sp) {
        scan_range_push(c->saved_sp, c->stack_top);          /* live stack */
        scan_range_push(&c->ctx, (char *)&c->ctx + sizeof c->ctx);  /* regs */
    }
}
#endif

/* The conservative scan reads raw stack memory — dead frames, redzones, all
 * of it. That is by design, but it is exactly what AddressSanitizer polices,
 * so exempt this one function. (ASan runs also need
 * ASAN_OPTIONS=detect_stack_use_after_return=0 — fake stacks would move
 * locals off the real stack and genuinely break root scanning.) */
#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer)
__attribute__((no_sanitize_address))
#endif
static void gc_scan_range(void *lo_, void *hi_) {
    /* Align up to pointer size; scan every word in [lo, hi). */
    uintptr_t lo = ((uintptr_t)lo_ + sizeof(uintptr_t) - 1) & ~(sizeof(uintptr_t) - 1);
    for (uintptr_t *p = (uintptr_t *)lo; (void *)p < hi_; p++)
        gc_mark_conservative(*p);
}

static bool method_noted(const char *dotted);   /* user-implemented .method names */
static Clove *g_var_meta;   /* var metadata side table (see "Var metadata") */

/* The stack scan starts at `regs`, so whatever lies above it in this frame is
 * scanned too. Uninitialized words there are stale stack contents that pin
 * dead data (a dropped 5M-element vector survived every explicit (gc)), so
 * the frame holds only `regs`, zeroed first because setjmp leaves glibc's
 * 128-byte saved signal mask unwritten. The collector runs below it. */
static __attribute__((noinline)) void gc_collect_from(jmp_buf *regsp);

static __attribute__((noinline)) void gc_collect_regs(void);
static __attribute__((noinline)) CLOVE_NO_ASAN void stack_scrub(void);

/* The collector's own frames land on stack whatever ran there last left
 * behind (persistent!'s frames held the transient a moment ago), and any
 * slot they reserve but never write would be scanned as a root. Zero that
 * stretch first: everything below this frame is dead. */
static __attribute__((noinline)) void gc_collect(void) {
    stack_scrub();
    gc_collect_regs();
}

static __attribute__((noinline)) void gc_collect_regs(void) {
    /* Flush callee-saved registers onto the stack so the scan sees them.
     * glibc's setjmp mangles rbp (pointer guard), so a root the caller keeps
     * in rbp is not visible in `regs`; __builtin_unwind_init makes this
     * frame save every callee-saved register, above `regs`. */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__EMSCRIPTEN__)
    __builtin_unwind_init();
#endif
    jmp_buf regs;
    memset(&regs, 0, sizeof regs);
    setjmp(regs);
    gc_collect_from(&regs);
}

static __attribute__((noinline)) void gc_collect_from(jmp_buf *regsp) {
    gc_allocs = 0;
    gc_extra_bytes = 0;
    gc_refresh_bounds();   /* O(1) reject range for the conservative scan */
#ifdef __EMSCRIPTEN__
    /* wasm locals live outside linear memory, invisible to the stack scan
     * below (which only sees the shadow stack). Under ASYNCIFY this unwinds
     * every frame into a heap buffer, scans it, and rewinds; the rewind
     * resumes from the event loop, so a GC makes the caller's eval async. */
    emscripten_scan_registers(gc_scan_range);
#endif

    gc_mark(NIL); gc_mark(TRUE); gc_mark(FALSE); gc_mark(EMPTY); gc_mark(EMPTY_VEC);
    gc_mark(cur_exc);  /* exception value may be in flight between throw and catch */
    for (size_t vi = 0; vi < vsp; vi++) gc_mark(vstack[vi]);
    /* trace frames: a VM tail-call frame can outlive the chunk whose const
     * pool owns the form, so the frames must be roots in their own right */
    for (int ei = 0; ei < eval_sp; ei++) gc_mark(eval_stack[ei]);
    gc_mark(g_tc_form);
    gc_mark(rd_file_cell);
    gc_mark(g_var_meta);
    for (int i = 0; i < gc_n_root_envs; i++) gc_mark_env(gc_root_envs[i]);

    /* Active stack scan. When a coroutine is running, the live C stack is the
     * coro's, not main's — scan between the real SP and the active stack's
     * high bound (the coro's stack top, or main's gc_stack_base). */
    void *active_top = gc_stack_base;
#ifdef CLOVE_HAVE_CORO
    if (coro_current) {
        active_top = coro_current->stack_top;
        gc_mark(coro_current->self);   /* root the running coro + its resume chain */
        /* main's value stack is suspended too (the global vstack is the coro's). */
        if (main_s_vstack)
            for (size_t vi = 0; vi < main_s_vsp; vi++) gc_mark(main_s_vstack[vi]);
        /* main is suspended at the point it entered coro-land: scan its frames
         * plus its saved registers (held in coro_main_ctx). */
        if (coro_main_saved_sp && gc_stack_base) {
            void *lo = coro_main_saved_sp < gc_stack_base ? coro_main_saved_sp : gc_stack_base;
            void *hi = coro_main_saved_sp < gc_stack_base ? gc_stack_base : coro_main_saved_sp;
            gc_scan_range(lo, hi);
        }
        gc_scan_range(&coro_main_ctx, (char *)&coro_main_ctx + sizeof coro_main_ctx);
    }
#endif
    if (active_top) {
        void *sp = regsp;
        void *lo = sp < active_top ? sp : active_top;
        void *hi = sp < active_top ? active_top : sp;
        gc_scan_range(lo, hi);
    }
    gc_scan_range(regsp, (char *)regsp + sizeof *regsp);

    /* Sweep cells: free owned arrays once, rebuild the free list. Blocks
     * left with no live cell move to `empty` (or `idle`, when nothing was
     * allocated in them all cycle); after the new threshold is known, some
     * rejoin the pool and the rest go back to the OS. */
    size_t live = 0, freed = 0, spare = 0;
    CellBlock *empty = NULL, *idle = NULL;
    Clove *fl_tail = NULL;              /* last cell of the free list */
    cell_freelist = NULL;
    for (CellBlock **pb = &cell_blocks; *pb; ) {
        CellBlock *b = *pb;
        size_t blive = 0, freed0 = freed;
        Clove *bhead = NULL, *btail = NULL;
        for (size_t i = 0; i < b->used; i++) {
            Clove *c = &b->cells[i];
            if (c->gcmark) { c->gcmark = 0; live++; blive++; continue; }
            if (c->tag != CLOVE_FREE) {
                switch (c->tag) {
                    case CLOVE_STRING: free(c->as.str); break;
                    case CLOVE_IARRAY: free(c->as.iarr.data); break;
                    case CLOVE_BIGINT: free(c->as.big.mag); break;
                    case CLOVE_CHUNK:
                        free(c->as.chunk.code);
                        free(c->as.chunk.consts);
                        break;
                    case CLOVE_VECTOR: tail_free(c->as.vec.tail, c->as.vec.taillen); break;
                    case CLOVE_TVEC:   chunk32_free(c->as.vec.tail); break;
                    case CLOVE_HNODE: kids_free(c->as.hnode.kids, c->as.hnode.nkids); break;
                    case CLOVE_RECUR:
                        if (c->as.recur.spill) free(c->as.recur.iv[0]);
                        break;
#ifdef CLOVE_HAVE_CORO
                    case CLOVE_CORO:
                        if (c->as.coro) {
                            coro_free_stacks(c->as.coro);
                            free(c->as.coro);
                        }
                        break;
#endif
                    default: break;  /* maps own nothing — their root is a cell */
                }
                c->tag = CLOVE_FREE;
                freed++;
            }
            memset(&c->as, 0, sizeof c->as);
            c->as.cons.head = bhead;
            bhead = c;
            if (!btail) btail = c;
        }
        if (blive == 0) {                  /* unlink; decided below */
            *pb = b->next;
            if (freed == freed0) { b->next = idle; idle = b; }
            else { b->next = empty; empty = b; }
            continue;
        }
        if (bhead) {
            if (!cell_freelist) fl_tail = btail;
            btail->as.cons.head = cell_freelist;
            cell_freelist = bhead;
        }
        spare += CELL_BLOCK_N - blive;     /* includes a fresh block's unbumped tail */
        pb = &b->next;
    }

    /* Sweep envs: free owned binding chains, rebuild the free list. An env
     * block left with no live env is freed when nothing was allocated in it
     * all cycle (a lazy pipeline can hold a million closures' envs at its
     * peak); (gc) also frees the empty ones beyond 3x the live envs. */
    env_freelist = NULL;
    CloveEnv *env_fl_tail = NULL;
    size_t env_live = 0, env_spare = 0;
    EnvBlock *env_empty = NULL;
    for (EnvBlock **pb = &env_blocks; *pb; ) {
        EnvBlock *b = *pb;
        size_t blive = 0;
        bool touched = false;
        CloveEnv *bhead = NULL, *btail = NULL;
        for (size_t i = 0; i < b->used; i++) {
            CloveEnv *e = &b->envs[i];
            if (e->gcmark) { e->gcmark = 0; live++; blive++; continue; }
            if (!e->gcfree) {
                touched = true;
                for (Binding *bn = e->bindings; bn; ) {
                    Binding *next = bn->next;
                    bn->next = binding_freelist;
                    binding_freelist = bn;
                    bn = next;
                }
                e->gcfree = 1;
            }
            e->bindings = NULL;
            e->nslots = 0;
            e->parent = bhead;
            bhead = e;
            if (!btail) btail = e;
        }
        if (blive == 0 && b->used == ENV_BLOCK_N &&      /* the bump block stays */
            (!touched || gc_stress || gc_explicit)) {    /* decided below */
            *pb = b->next;
            b->next = env_empty;
            env_empty = b;
            continue;
        }
        if (bhead) {
            if (!env_freelist) env_fl_tail = btail;
            btail->parent = env_freelist;
            env_freelist = bhead;
        }
        env_live += blive;
        env_spare += ENV_BLOCK_N - blive;
        pb = &b->next;
    }
    size_t env_keep = env_live * 3 > 64u * ENV_BLOCK_N ? env_live * 3 : 64u * ENV_BLOCK_N;
    size_t env_blocks_freed = 0;
    EnvBlock **etail = &env_blocks;
    while (*etail) etail = &(*etail)->next;
    while (env_empty) {
        EnvBlock *b = env_empty;
        env_empty = b->next;
        if (!gc_explicit || env_spare >= env_keep) { free(b); env_blocks_freed++; continue; }
        for (size_t i = 0; i < ENV_BLOCK_N; i++) {   /* append to the free list */
            CloveEnv *e = &b->envs[i];
            e->parent = NULL;
            if (env_fl_tail) env_fl_tail->parent = e; else env_freelist = e;
            env_fl_tail = e;
        }
        env_spare += ENV_BLOCK_N;
        b->next = NULL;
        *etail = b;
        etail = &b->next;
    }

    gc_freed_last = freed;
    gc_released = gc_explicit;
    if (getenv("CLOVE_GC_LOG")) {
        size_t tagn[CLOVE_TNODE + 1] = {0};
        for (CellBlock *b = cell_blocks; b; b = b->next)
            for (size_t i = 0; i < b->used; i++)
                if (b->cells[i].tag != CLOVE_FREE && b->cells[i].tag <= CLOVE_TNODE)
                    tagn[b->cells[i].tag]++;
        fprintf(stderr, "[gc] live=%zu freed=%zu", live, freed);
        for (int t = 0; t <= CLOVE_TNODE; t++)
            if (tagn[t] > 100000) fprintf(stderr, " tag%d=%zu", t, tagn[t]);
        size_t nb = 0, ne = 0;
        for (CellBlock *b = cell_blocks; b; b = b->next) nb++;
        for (CellBlock *b = empty; b; b = b->next) ne++;
        for (CellBlock *b = idle; b; b = b->next) ne++;
        size_t nenv = 0;
        for (EnvBlock *b = env_blocks; b; b = b->next) nenv++;
        fprintf(stderr, " blocks=%zu empty=%zu envblocks=%zu floor=%zu\n", nb, ne, nenv, churn_floor);
    }
    /* 4x headroom (heap = 4x live at the next collection, capped below for
     * big live sets): GC was ~60% of runtime on allocation-heavy workloads
     * at 2x (AoC profile, 2026-06). Mark cost scales with live data, so
     * collecting half as often nearly halves GC time for 2x peak waste.
     *
     * Adaptive floor: compute-heavy code keeps a tiny live set but churns
     * millions of short-lived cells (e.g. lazy-seq pipelines), so the fixed
     * per-collection cost (conservative stack scan + root marking) dominates
     * — collecting every 1M allocs wastes it. When a collection reclaims
     * almost everything (live ≪ heap), grow the floor so we collect less
     * often; when much survives (retentive), shrink it back to cap memory.
     * Bounded by GC_CHURN_CAP (peak ≈ that many cells of garbage). */
    size_t total = live + freed;
    if (gc_explicit && !gc_idling)
        churn_floor = GC_MIN_THRESHOLD;   /* (gc): start over from the floor */
    else if (live * 8 < total && churn_floor < GC_CHURN_CAP)
        churn_floor *= 2;                 /* <12.5% live: amortize fixed cost */
    else if (live * 2 > total && churn_floor > GC_MIN_THRESHOLD)
        churn_floor /= 2;                 /* >50% live: tighten, save memory */
    /* ...but never more than 16x live: the floor pays off when live data is
     * pinned in bulk, not for a tiny live set, where it only made the heap
     * big (03-loop: 52k live cells, 8M floor, 530 MB RSS, 22% system time
     * faulting it in; at 16x live: 72 MB and 3%, same user time) */
    while (churn_floor > GC_MIN_THRESHOLD && churn_floor > live * 16) churn_floor /= 2;
    size_t floor = churn_floor;
    /* headroom is 3x live, but at most GC_CHURN_CAP cells: a 14M-cell live
     * set used to wait for 56M more allocations, ~3.5 GB of garbage */
    size_t room = live * 3 < GC_CHURN_CAP ? live * 3 : GC_CHURN_CAP;
    gc_threshold = live + room > floor ? live + room : floor;

    /* Keep empty blocks until the pool can absorb the next cycle's
     * allocations without growing; unmap the rest. A block nothing was
     * allocated in for a whole cycle goes regardless: the free list hands
     * out the holes in partly-live blocks first and kept blocks last, so a
     * block the last cycle never reached is one the workload doesn't need.
     * An explicit (gc) keeps only a margin. Stress mode unmaps every empty
     * block, to exercise this path. Kept blocks go at the tail of the block
     * list so bump allocation in the head block is unaffected. */
    size_t keep = gc_threshold;
    if (gc_explicit) keep = live * 2 > GC_MIN_THRESHOLD ? live * 2 : GC_MIN_THRESHOLD;
    for (CellBlock *b; (b = idle); ) { idle = b->next; cell_block_free(b); }
    CellBlock **tailp = &cell_blocks;
    while (*tailp) tailp = &(*tailp)->next;
    while (empty) {
        CellBlock *b = empty;
        empty = b->next;
        if (gc_stress || spare >= keep) { cell_block_free(b); continue; }
        for (size_t i = 0; i < b->used; i++) {     /* append to the free list */
            Clove *c = &b->cells[i];
            c->as.cons.head = NULL;
            if (fl_tail) fl_tail->as.cons.head = c; else cell_freelist = c;
            fl_tail = c;
        }
        spare += b->used;
        b->next = NULL;
        *tailp = b;
        tailp = &b->next;
    }
    pool_trimmed = 0;
    chunk_pools_trim();
    /* the mark worklist grows to the deepest mark ever seen (8 bytes per
     * queued cell: ~100 MB after a 5M-element vector); drop it if large */
    if (mark_cap > (1u << 20)) { free(mark_stack); mark_stack = NULL; mark_cap = 0; }
#ifdef __GLIBC__
    /* glibc keeps freed small chunks in its heap; after a big release ask it
     * to return the pages (cell blocks are mmap'd and need no trim) */
    if (pool_trimmed + env_blocks_freed * sizeof(EnvBlock) > (8u << 20) || gc_explicit)
        malloc_trim(0);
#endif
    (void)env_blocks_freed;   /* read only under glibc */
}

#define GC_BYTES_CAP (256u << 20)   /* string-churn slack ceiling: 256MB */

static void maybe_gc(void) {
    if (++gc_allocs >= (gc_stress ? 512 : gc_threshold) ||
        gc_extra_bytes >= GC_BYTES_CAP)
        gc_collect();
}

/* Idle collection. A program that stops allocating never reaches the next
 * threshold, so it would hold its last cycle's heap for as long as it sleeps
 * or waits for input. Natives about to block call gc_idle first: it runs a
 * releasing collection, like (gc), when a regular collection ran since memory
 * was last given back or a fair amount was allocated since the last one.
 * At most one a second (a loop that sleeps between bursts pays for regrowing
 * the heap after each), and never more than 1/20 of the time. */
static uint64_t gc_idle_next;   /* monotonic ms before which gc_idle waits */

static uint64_t mono_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static bool gc_idle_due(void) {
#ifdef __EMSCRIPTEN__
    return false;   /* a GC there unwinds the caller (ASYNCIFY) */
#endif
    if (!gc_stack_base) return false;
    if (gc_released && gc_allocs < (1u << 16) && gc_extra_bytes < (4u << 20)) return false;
    return mono_ms() >= gc_idle_next;
}

static void gc_idle(void) {
    if (!gc_idle_due()) return;
    uint64_t t0 = mono_ms();
    gc_explicit = gc_idling = true;
    gc_collect();
    gc_explicit = gc_idling = false;
    uint64_t t1 = mono_ms(), wait = 20 * (t1 - t0);
    gc_idle_next = t1 + (wait > 1000 ? wait : 1000);
}

/* Before a read on fd: collect only if the read would block. */
static void gc_idle_fd(int fd) {
    if (!gc_idle_due()) return;
#ifndef _WIN32
    struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
    if (poll(&p, 1, 0) > 0) {        /* data waiting: not idle. Probe again */
        gc_idle_next = mono_ms() + 10;   /* later, not once per line */
        return;
    }
#else
    (void)fd;
#endif
    gc_idle();
}

/* ───── Hashing ──────────────────────────────────────────────────────── */

/* Must agree with clove_eq: (= 1 1N) → same hash; (= [1 2] '(1 2)) → lists
 * and vectors hash identically (ordered); maps hash order-independently.
 * Doubles never = an integer, so they hash by bits alone. */

static uint32_t mix64(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32_t)x;
}

static Clove *map_entry_list(Clove *m);
typedef bool (*EntryFn)(Clove *k, Clove *v, void *ctx);
static bool map_each(Clove *m, EntryFn f, void *ctx);
static uint32_t clove_hash(Clove *v);
static bool hash_entry_sum(Clove *k, Clove *v, void *ctx) {
    *(uint32_t *)ctx += clove_hash(k) * 31 + clove_hash(v);
    return true;
}

static uint32_t clove_hash(Clove *v) {
    if (v == NULL || v == NIL) return 0x9e3779b9u;
    if (v->tag >= CLOVE_LIST) clove_check_stack();   /* collections recurse */
    switch (v->tag) {
        case CLOVE_NIL:  return 0x9e3779b9u;
        case CLOVE_BOOL: return v->as.b ? 1231u : 1237u;
        case CLOVE_INT:  return mix64((uint64_t)v->as.i);
        case CLOVE_BIGINT: { int64_t i;   /* (= 1 1N), so they must hash alike */
            if (int_value(v, &i)) return mix64((uint64_t)i);
            uint64_t h = v->as.big.sign < 0 ? 2166136261u : 0;
            for (uint32_t i = 0; i < v->as.big.n; i++) h = h * 31 + v->as.big.mag[i];
            return mix64(h); }
        case CLOVE_RATIO: return mix64(clove_hash(v->as.ratio.num) * 31 + clove_hash(v->as.ratio.den));
        case CLOVE_BIGDEC: {   /* = is by value, so hash the trailing-zero-stripped form */
            Clove *u = v->as.bigdec.u, *q, *r; int64_t sc = v->as.bigdec.s;
            if (big_is_zero(u)) sc = 0;
            else for (;;) { big_divmod(u, mk_int(10), &q, &r); if (!big_is_zero(r)) break; u = q; sc--; }
            return mix64(clove_hash(u) * 31 + (uint64_t)sc + 0x9e3779b97f4a7c15ull);
        }
        case CLOVE_DOUBLE: {
            double d = v->as.d == 0.0 ? 0.0 : v->as.d;   /* (= 0.0 -0.0) */
            uint64_t bits;
            memcpy(&bits, &d, sizeof bits);
            return mix64(bits);
        }
        case CLOVE_STRING:  return fnv1a(v->as.str, v->as.strx.nbytes);
        case CLOVE_CHAR:    return mix64((uint64_t)(uint32_t)v->as.chr) ^ 0x9b3d6f2au;
        case CLOVE_KEYWORD: return v->as.kwc.hash;
        case CLOVE_SYMBOL:  return fnv1a(v->as.sym, strlen(v->as.sym)) ^ 0x2545f491u;
        case CLOVE_LAZY:
            return clove_hash(to_seq(v));
        case CLOVE_EMPTY:   /* () hashes like an empty list/vector (= () []) */
        case CLOVE_LIST: {
            uint32_t h = 1;
            /* seq1: a cons may end in a lazy tail, e.g. (seq v) of a vector */
            for (Clove *l = v; l && l->tag == CLOVE_LIST; l = seq1(l->as.cons.tail))
                h = h * 31 + clove_hash(l->as.cons.head);
            return h;
        }
        case CLOVE_VECTOR: {
            uint32_t h = 1;  /* same scheme as lists — sequential equality */
            for (size_t i = 0; i < vec_len(v); i++)
                h = h * 31 + clove_hash(vec_nth(v, i));
            return h;
        }
        case CLOVE_MAP: case CLOVE_SET: {
            uint32_t h = v->tag == CLOVE_SET ? 0xa5e3u : 0;  /* order-independent sum */
            map_each(v, hash_entry_sum, &h);
            return h;
        }
        case CLOVE_SORTED: {  /* must match the hash of an equal hash set/map */
            bool is_map = v->as.sorted.is_map;
            uint32_t h = is_map ? 0 : 0xa5e3u;
            for (Clove *e = sorted_entry_list(v); e != NIL; e = e->as.cons.tail) {
                Clove *ent = e->as.cons.head;
                Clove *k = is_map ? vec_nth(ent, 0) : ent;
                h += clove_hash(k) * 31 + clove_hash(is_map ? vec_nth(ent, 1) : ent);
            }
            return h;
        }
        default:  /* fns, natives, atoms: identity hash (cells never move) */
            return mix64((uint64_t)(uintptr_t)v);
    }
}

/* ───── HAMT persistent maps ─────────────────────────────────────────── */

#define HAMT_BITS 5u
#define HAMT_MASK 31u

static unsigned popcnt32(uint32_t x) {   /* SWAR: without -mpopcnt the
                                            builtin is a libgcc call */
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    x = (x + (x >> 4)) & 0x0f0f0f0fu;
    return (x * 0x01010101u) >> 24;
}

/* Pool of 32-pointer (256 B) chunks for vector tails and 32-slot trie
 * nodes — both die young, so a free list beats malloc/free churn. The
 * next-chunk pointer reuses the first slot. */
static Clove **chunk32_freelist;
static size_t chunk32_nfree, chunk32_low;   /* low: fewest free since last GC */

static Clove **chunk32_alloc(void) {
    if (chunk32_freelist) {
        Clove **p = chunk32_freelist;
        chunk32_freelist = (Clove **)p[0];
        if (--chunk32_nfree < chunk32_low) chunk32_low = chunk32_nfree;
        return p;
    }
    return xmalloc(sizeof(Clove *) * 32);
}

static void chunk32_free(Clove **p) {
    p[0] = (Clove *)chunk32_freelist;
    chunk32_freelist = p;
    chunk32_nfree++;
}

/* Size-classed free lists for vector tails (1..32 pointers) and HAMT kid
 * arrays (up to 64). Sizes repeat heavily under conj/assoc churn, so
 * exact-size recycling avoids both malloc traffic and the memory inflation
 * of always-32 chunks. */
#define POOL_MAX 64
static Clove **tail_freelist[POOL_MAX + 1];
static size_t tail_nfree[POOL_MAX + 1], tail_low[POOL_MAX + 1];

static Clove **tail_alloc(uint8_t n) {
    if (n == 0) n = 1;
    gc_extra_bytes += sizeof(Clove *) * n;   /* counted toward the byte cap */
    if (tail_freelist[n]) {
        Clove **p = tail_freelist[n];
        tail_freelist[n] = (Clove **)p[0];
        if (--tail_nfree[n] < tail_low[n]) tail_low[n] = tail_nfree[n];
        return p;
    }
    return xmalloc(sizeof(Clove *) * n);
}

static void tail_free(Clove **p, uint8_t n) {
    if (n == 0) n = 1;
    p[0] = (Clove *)tail_freelist[n];
    tail_freelist[n] = p;
    tail_nfree[n]++;
}

/* After a sweep: free the arrays a pool held unused through the whole last
 * cycle (its low-water mark), so dropping a big vector or map gives its node
 * arrays back, while steady churn, which drains the pool, keeps recycling. */
static void pool_trim(Clove ***list, size_t *nfree, size_t *low, size_t width) {
    size_t k = gc_explicit || *low > *nfree ? *nfree : *low;
    pool_trimmed += k * width * sizeof(Clove *);
    for (; k; k--) {
        Clove **p = *list;
        *list = (Clove **)p[0];
        (*nfree)--;
        free(p);
    }
    *low = *nfree;
}
static void chunk_pools_trim(void) {
    pool_trim(&chunk32_freelist, &chunk32_nfree, &chunk32_low, 32);
    for (int n = 1; n <= POOL_MAX; n++)
        pool_trim(&tail_freelist[n], &tail_nfree[n], &tail_low[n], (size_t)n);
}

/* A HAMT or vector-trie node's kid array: 32 slots come from the chunk
 * pool, other sizes up to POOL_MAX from the size-classed pools. The caller
 * counts the bytes toward the GC cap. */
static Clove **kids_alloc(uint16_t n) {
    if (n == 32) return chunk32_alloc();
    if (n > POOL_MAX) return xmalloc(sizeof(Clove *) * n);
    if (n == 0) n = 1;
    Clove **p = tail_freelist[n];
    if (!p) return xmalloc(sizeof(Clove *) * n);
    tail_freelist[n] = (Clove **)p[0];
#if defined(__GNUC__) || defined(__clang__)
    if (tail_freelist[n]) __builtin_prefetch(tail_freelist[n], 1);   /* the pool is cold after a sweep */
#endif
    if (--tail_nfree[n] < tail_low[n]) tail_low[n] = tail_nfree[n];
    return p;
}
static void kids_free(Clove **p, uint16_t n) {
    if (n == 32) chunk32_free(p);
    else if (n > POOL_MAX) free(p);
    else tail_free(p, (uint8_t)n);
}

/* Allocate a node with zeroed kid slots. Callers fill the slots immediately
 * (no allocation in between), so a mid-fill GC can never trace garbage. */
static Clove *mk_hnode(uint32_t bitmap, uint16_t nkids, bool collision, uint32_t chash) {
    Clove *n = alloc(CLOVE_HNODE);
    gc_extra_bytes += sizeof(Clove *) * (nkids ? nkids : 1);  /* kid arrays
        dodge gc_allocs ticks — HAMT churn built 17GB of slack unseen */
    n->as.hnode.kids = kids_alloc(nkids);
    memset(n->as.hnode.kids, 0, sizeof(Clove *) * (nkids ? nkids : 1));
    n->as.hnode.bitmap = bitmap;
    n->as.hnode.nkids = nkids;
    n->as.hnode.collision = collision;
    n->as.hnode.chash = chash;
    return n;
}

/* mk_hnode for a caller that writes every kid slot before its next
 * allocation: skips zeroing the array. */
static Clove *mk_hnode_nz(uint32_t bitmap, uint16_t nkids, bool collision, uint32_t chash) {
    Clove *n = alloc(CLOVE_HNODE);
    gc_extra_bytes += sizeof(Clove *) * (nkids ? nkids : 1);
    n->as.hnode.kids = kids_alloc(nkids);
    n->as.hnode.bitmap = bitmap;
    n->as.hnode.nkids = nkids;
    n->as.hnode.collision = collision;
    n->as.hnode.chash = chash;
    return n;
}

static bool hamt_find(Clove *node, uint32_t shift, uint32_t hash, Clove *key, Clove **out) {
    while (node) {
        if (node->as.hnode.array) {
            node = node->as.hnode.kids[(hash >> shift) & HAMT_MASK];
            shift += HAMT_BITS;
            continue;
        }
        if (node->as.hnode.collision) {
            if (hash != node->as.hnode.chash) return false;
            for (size_t i = 0; i < node->as.hnode.nkids; i += 2)
                if (clove_eq(node->as.hnode.kids[i], key)) {
                    if (out) *out = node->as.hnode.kids[i + 1];
                    return true;
                }
            return false;
        }
        uint32_t bit = 1u << ((hash >> shift) & HAMT_MASK);
        if (!(node->as.hnode.bitmap & bit)) return false;
        size_t pos = popcnt32(node->as.hnode.bitmap & (bit - 1));
        Clove *k = node->as.hnode.kids[2 * pos];
        Clove *v = node->as.hnode.kids[2 * pos + 1];
        if (k) {
            if (clove_eq(k, key)) { if (out) *out = v; return true; }
            return false;
        }
        node = v;          /* descend into subnode */
        shift += HAMT_BITS;
    }
    return false;
}

/* Build the smallest tree holding two distinct-hash entries below `shift`. */
static Clove *hamt_two(uint32_t shift, uint32_t h1, Clove *k1, Clove *v1,
                      uint32_t h2, Clove *k2, Clove *v2) {
    if (shift >= 32) {  /* full hash consumed: true collision */
        Clove *n = mk_hnode(0, 4, true, h1);
        n->as.hnode.kids[0] = k1; n->as.hnode.kids[1] = v1;
        n->as.hnode.kids[2] = k2; n->as.hnode.kids[3] = v2;
        return n;
    }
    uint32_t i1 = (h1 >> shift) & HAMT_MASK, i2 = (h2 >> shift) & HAMT_MASK;
    if (i1 == i2) {
        Clove *child = hamt_two(shift + HAMT_BITS, h1, k1, v1, h2, k2, v2);
        Clove *n = mk_hnode(1u << i1, 2, false, 0);
        n->as.hnode.kids[0] = NULL; n->as.hnode.kids[1] = child;
        return n;
    }
    Clove *n = mk_hnode((1u << i1) | (1u << i2), 4, false, 0);
    if (i1 < i2) {
        n->as.hnode.kids[0] = k1; n->as.hnode.kids[1] = v1;
        n->as.hnode.kids[2] = k2; n->as.hnode.kids[3] = v2;
    } else {
        n->as.hnode.kids[0] = k2; n->as.hnode.kids[1] = v2;
        n->as.hnode.kids[2] = k1; n->as.hnode.kids[3] = v1;
    }
    return n;
}

/* Array nodes. A bitmap node about to hold more than HAMT_ARRAY_MIN
 * entries becomes an array node, its inline entries pushed down a level into
 * one-entry nodes; an array node left with HAMT_PACK_MAX children packs back
 * into a bitmap node of subnodes. A dense level then copies 32 slots per
 * path copy instead of 64 (half the bytes a big map's update churns). */
#define HAMT_ARRAY_MIN 16
#define HAMT_PACK_MAX 8

static Clove *mk_anode(uint32_t bitmap, uint32_t id) {
    Clove *n = mk_hnode(bitmap, 32, false, 0);
    n->as.hnode.array = true;
    n->as.hnode.edit_id = id;
    return n;
}

static Clove *anode_copy(Clove *node) {
    Clove *n = mk_hnode_nz(node->as.hnode.bitmap, 32, false, 0);
    n->as.hnode.array = true;
    memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * 32);
    return n;
}

/* The array node for bitmap node `node` at `shift`; new nodes get edit id
 * `id`. Slots fill one by one, so a collection mid-way sees NULLs. */
static Clove *hamt_promote(Clove *node, uint32_t shift, uint32_t id) {
    Clove *a = mk_anode(0, id);
    uint32_t bm = node->as.hnode.bitmap;
    size_t pos = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (!(bm & (1u << i))) continue;
        Clove *k = node->as.hnode.kids[2 * pos], *v = node->as.hnode.kids[2 * pos + 1];
        pos++;
        if (k) {
            uint32_t h = clove_hash(k);
            Clove *c = mk_hnode(1u << ((h >> (shift + HAMT_BITS)) & HAMT_MASK), 2, false, 0);
            c->as.hnode.kids[0] = k;
            c->as.hnode.kids[1] = v;
            c->as.hnode.edit_id = id;
            v = c;
        }
        a->as.hnode.kids[i] = v;
        a->as.hnode.bitmap |= 1u << i;
    }
    return a;
}

/* Array node `node` without child `skip`, as a bitmap node of subnodes
 * (NULL when nothing is left). */
static Clove *hamt_pack(Clove *node, unsigned skip, uint32_t id) {
    uint32_t bm = node->as.hnode.bitmap & ~(1u << skip);
    if (!bm) return NULL;
    Clove *n = mk_hnode_nz(bm, (uint16_t)(2 * popcnt32(bm)), false, 0);
    n->as.hnode.edit_id = id;
    size_t p = 0;
    for (unsigned i = 0; i < 32; i++)
        if (bm & (1u << i)) {
            n->as.hnode.kids[2 * p] = NULL;
            n->as.hnode.kids[2 * p + 1] = node->as.hnode.kids[i];
            p++;
        }
    return n;
}

/* What hamt_assoc does with a key already present: */
enum { HA_REPLACE,   /* store val */
       HA_ENTRY,     /* val is a fresh map entry cell: give it the old entry's
                      * key and stamp, unless the value is the same */
       HA_KEEP };    /* sets: keep the element already there */

/* For a key found holding ev: false when the node stays as it is. */
static bool hamt_replace(int mode, Clove *ev, Clove *val) {
    if (mode == HA_KEEP) return false;
    if (mode == HA_REPLACE) return ev != val;
    if (ev->as.tnode.val == val->as.tnode.val) return false;
    val->as.tnode.key = ev->as.tnode.key;
    val->as.tnode.size = ev->as.tnode.size;
    return true;
}

/* Path-copying insert. Children are computed before parents are allocated,
 * so every intermediate node is stack-reachable when a GC can fire. Returns
 * node itself when nothing changes. */
static Clove *hamt_assoc(Clove *node, uint32_t shift, uint32_t hash,
                        Clove *key, Clove *val, int mode, bool *added) {
    if (!node) {
        Clove *n = mk_hnode(1u << ((hash >> shift) & HAMT_MASK), 2, false, 0);
        n->as.hnode.kids[0] = key; n->as.hnode.kids[1] = val;
        *added = true;
        return n;
    }
    if (node->as.hnode.array) {
        uint32_t idx = (hash >> shift) & HAMT_MASK;
        Clove *child = node->as.hnode.kids[idx];
        Clove *nc = hamt_assoc(child, shift + HAMT_BITS, hash, key, val, mode, added);
        if (nc == child) return node;
        Clove *n = anode_copy(node);
        n->as.hnode.kids[idx] = nc;
        n->as.hnode.bitmap |= 1u << idx;
        return n;
    }
    if (node->as.hnode.collision) {
        if (hash == node->as.hnode.chash) {
            uint16_t n_old = node->as.hnode.nkids;
            for (size_t i = 0; i < n_old; i += 2) {
                if (clove_eq(node->as.hnode.kids[i], key)) {
                    *added = false;
                    if (!hamt_replace(mode, node->as.hnode.kids[i + 1], val)) return node;
                    Clove *n = mk_hnode_nz(0, n_old, true, hash);
                    memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * n_old);
                    n->as.hnode.kids[i + 1] = val;
                    return n;
                }
            }
            Clove *n = mk_hnode_nz(0, (uint16_t)(n_old + 2), true, hash);
            memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * n_old);
            n->as.hnode.kids[n_old] = key;
            n->as.hnode.kids[n_old + 1] = val;
            *added = true;
            return n;
        }
        /* Different hash: wrap the collision node one level down and retry. */
        Clove *wrap = mk_hnode(1u << ((node->as.hnode.chash >> shift) & HAMT_MASK), 2, false, 0);
        wrap->as.hnode.kids[0] = NULL;
        wrap->as.hnode.kids[1] = node;
        return hamt_assoc(wrap, shift, hash, key, val, mode, added);
    }
    uint32_t bit = 1u << ((hash >> shift) & HAMT_MASK);
    size_t pos = popcnt32(node->as.hnode.bitmap & (bit - 1));
    uint16_t n_old = node->as.hnode.nkids;
    if (!(node->as.hnode.bitmap & bit)) {
        if (n_old / 2 >= HAMT_ARRAY_MIN && shift + HAMT_BITS < 32) {
            Clove *a = hamt_promote(node, shift, 0);
            Clove *c = hamt_assoc(NULL, shift + HAMT_BITS, hash, key, val, mode, added);
            a->as.hnode.kids[(hash >> shift) & HAMT_MASK] = c;
            a->as.hnode.bitmap |= bit;
            return a;
        }
        /* New slot: copy with a 2-wide gap at the insertion point. */
        Clove *n = mk_hnode_nz(node->as.hnode.bitmap | bit, (uint16_t)(n_old + 2), false, 0);
        memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * 2 * pos);
        n->as.hnode.kids[2 * pos] = key;
        n->as.hnode.kids[2 * pos + 1] = val;
        memcpy(n->as.hnode.kids + 2 * pos + 2, node->as.hnode.kids + 2 * pos,
               sizeof(Clove *) * (n_old - 2 * pos));
        *added = true;
        return n;
    }
    Clove *ek = node->as.hnode.kids[2 * pos];
    Clove *ev = node->as.hnode.kids[2 * pos + 1];
    Clove *replacement_k, *replacement_v;
    if (!ek) {                                   /* descend into subnode */
        replacement_k = NULL;
        replacement_v = hamt_assoc(ev, shift + HAMT_BITS, hash, key, val, mode, added);
        if (replacement_v == ev) return node;
    } else if (clove_eq(ek, key)) {               /* replace value in place */
        *added = false;
        if (!hamt_replace(mode, ev, val)) return node;
        replacement_k = ek;
        replacement_v = val;
    } else {                                     /* push both entries deeper */
        uint32_t ehash = clove_hash(ek);
        replacement_k = NULL;
        if (ehash == hash) {
            Clove *coll = mk_hnode(0, 4, true, hash);
            coll->as.hnode.kids[0] = ek;  coll->as.hnode.kids[1] = ev;
            coll->as.hnode.kids[2] = key; coll->as.hnode.kids[3] = val;
            replacement_v = coll;
        } else {
            replacement_v = hamt_two(shift + HAMT_BITS, ehash, ek, ev, hash, key, val);
        }
        *added = true;
    }
    Clove *n = mk_hnode_nz(node->as.hnode.bitmap, n_old, false, 0);
    memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * n_old);
    n->as.hnode.kids[2 * pos] = replacement_k;
    n->as.hnode.kids[2 * pos + 1] = replacement_v;
    return n;
}

static Clove *hamt_dissoc(Clove *node, uint32_t shift, uint32_t hash,
                         Clove *key, Clove **removed) {
    if (!node) { *removed = NULL; return NULL; }
    if (node->as.hnode.array) {
        uint32_t idx = (hash >> shift) & HAMT_MASK;
        Clove *child = node->as.hnode.kids[idx];
        Clove *nc = hamt_dissoc(child, shift + HAMT_BITS, hash, key, removed);
        if (!*removed) return node;
        if (!nc && popcnt32(node->as.hnode.bitmap) - 1 <= HAMT_PACK_MAX)
            return hamt_pack(node, idx, 0);
        Clove *n = anode_copy(node);
        n->as.hnode.kids[idx] = nc;
        if (!nc) n->as.hnode.bitmap &= ~(1u << idx);
        return n;
    }
    if (node->as.hnode.collision) {
        if (hash != node->as.hnode.chash) { *removed = NULL; return node; }
        uint16_t n_old = node->as.hnode.nkids;
        for (size_t i = 0; i < n_old; i += 2) {
            if (clove_eq(node->as.hnode.kids[i], key)) {
                *removed = node->as.hnode.kids[i + 1];
                if (n_old == 2) return NULL;
                Clove *n = mk_hnode_nz(0, (uint16_t)(n_old - 2), true, hash);
                memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * i);
                memcpy(n->as.hnode.kids + i, node->as.hnode.kids + i + 2,
                       sizeof(Clove *) * (n_old - i - 2));
                return n;
            }
        }
        *removed = NULL;
        return node;
    }
    uint32_t bit = 1u << ((hash >> shift) & HAMT_MASK);
    if (!(node->as.hnode.bitmap & bit)) { *removed = NULL; return node; }
    size_t pos = popcnt32(node->as.hnode.bitmap & (bit - 1));
    uint16_t n_old = node->as.hnode.nkids;
    Clove *ek = node->as.hnode.kids[2 * pos];
    Clove *ev = node->as.hnode.kids[2 * pos + 1];
    if (ek) {
        if (!clove_eq(ek, key)) { *removed = NULL; return node; }
        *removed = ev;
        if (n_old == 2) return NULL;
        Clove *n = mk_hnode_nz(node->as.hnode.bitmap & ~bit, (uint16_t)(n_old - 2), false, 0);
        memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * 2 * pos);
        memcpy(n->as.hnode.kids + 2 * pos, node->as.hnode.kids + 2 * pos + 2,
               sizeof(Clove *) * (n_old - 2 * pos - 2));
        return n;
    }
    Clove *child = hamt_dissoc(ev, shift + HAMT_BITS, hash, key, removed);
    if (!*removed) return node;
    if (child == NULL) {
        if (n_old == 2) return NULL;
        Clove *n = mk_hnode_nz(node->as.hnode.bitmap & ~bit, (uint16_t)(n_old - 2), false, 0);
        memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * 2 * pos);
        memcpy(n->as.hnode.kids + 2 * pos, node->as.hnode.kids + 2 * pos + 2,
               sizeof(Clove *) * (n_old - 2 * pos - 2));
        return n;
    }
    Clove *n = mk_hnode_nz(node->as.hnode.bitmap, n_old, false, 0);
    memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * n_old);
    n->as.hnode.kids[2 * pos + 1] = child;
    return n;
}

/* ── public map interface (same contract as the old assoc-array engine) ── */

static Clove *mk_map(void) {
    return alloc(CLOVE_MAP);  /* union zeroed: root NULL, count 0 */
}

/* Two representations, told apart by root:
 *   small (root NULL): order is a vector of k0 v0 k1 v1 ... (≤ MAP_SMALL
 *     entries, no holes) — PersistentArrayMap: linear scan, no hashing;
 *   big (root set): the HAMT maps key -> an entry cell carrying the value
 *     and an insertion stamp. Replacing a value keeps the stamp, so only
 *     the HAMT path is copied; iteration sorts entries by stamp.
 * Both iterate in insertion order. */
#define MAP_SMALL 8

static bool map_small_find(Clove *m, Clove *key, size_t *at) {
    Clove *o = m->as.map.order;
    if (!o) return false;
    Clove **kv = o->as.vec.tail;
    size_t n = o->as.vec.count;
    for (size_t i = 0; i < n; i += 2)
        if (kv[i] == key) { *at = i; return true; }
    for (size_t i = 0; i < n; i += 2)
        if (clove_eq(kv[i], key)) { *at = i; return true; }
    return false;
}

static bool map_find(Clove *m, Clove *key, Clove **out) {
    if (!m->as.map.root) {
        size_t at;
        if (!map_small_find(m, key, &at)) return false;
        if (out) *out = m->as.map.order->as.vec.tail[at + 1];
        return true;
    }
    Clove *ent;
    if (!hamt_find(m->as.map.root, 0, clove_hash(key), key, &ent)) return false;
    if (out) *out = ent->as.tnode.val;
    return true;
}

/* An entry cell: the key, its value, and its insertion stamp. */
static Clove *mk_mentry(Clove *k, Clove *v, uint32_t stamp) {
    Clove *e = alloc(CLOVE_TNODE);
    e->as.tnode.key = k;
    e->as.tnode.val = v;
    e->as.tnode.size = stamp;
    return e;
}

static Clove *map_assoc_big(Clove *m, Clove *k, Clove *v) {
    uint32_t h = clove_hash(k);
    bool added = false;
    /* stamped as new; HA_ENTRY restamps it if k is already there */
    Clove *ent = mk_mentry(k, v, m->as.map.count + m->as.map.dead);
    Clove *root = hamt_assoc(m->as.map.root, 0, h, k, ent, HA_ENTRY, &added);
    if (root == m->as.map.root) return m;              /* identical: no change */
    Clove *nm = alloc(CLOVE_MAP);  /* root is stack-rooted here */
    nm->as.map.root = root;
    nm->as.map.count = m->as.map.count + (added ? 1 : 0);
    nm->as.map.dead = m->as.map.dead;
    nm->meta = m->meta;
    return nm;
}

static Clove *map_small_cell(Clove *m, Clove **kv, size_t n) {
    Clove *nm = alloc(CLOVE_MAP);
    nm->meta = m->meta;
    nm->as.map.count = (uint32_t)(n / 2);
    if (n) nm->as.map.order = vec_cell(NULL, 0, (uint32_t)n, kv, (uint8_t)n, NULL);
    return nm;
}

static Clove *map_assoc(Clove *m, Clove *k, Clove *v) {
    if (m->as.map.root) return map_assoc_big(m, k, v);
    Clove *o = m->as.map.order;
    size_t n = o ? o->as.vec.count : 0, at;
    Clove *kv[2 * MAP_SMALL + 2];
    if (n) memcpy(kv, o->as.vec.tail, sizeof(Clove *) * n);
    if (map_small_find(m, k, &at)) {
        if (o->as.vec.tail[at + 1] == v) return m;   /* found => o is set */
        kv[at + 1] = v;                       /* keeps the original key */
        return map_small_cell(m, kv, n);
    }
    if (n < 2 * MAP_SMALL) {
        kv[n] = k; kv[n + 1] = v;
        return map_small_cell(m, kv, n + 2);
    }
    /* outgrew the array form: rebuild as a HAMT, order preserved */
    Clove *big = mk_map();
    for (size_t i = 0; i < n; i += 2) big = map_assoc_big(big, kv[i], kv[i + 1]);
    big = map_assoc_big(big, k, v);
    big->meta = m->meta;
    return big;
}

/* Put a big map's entries in stamp order: a[stamp] = entry, gaps NULL. */
static void hamt_scatter(Clove *node, Clove **a) {
    if (node->as.hnode.array) {
        for (size_t i = 0; i < 32; i++)
            if (node->as.hnode.kids[i]) hamt_scatter(node->as.hnode.kids[i], a);
        return;
    }
    for (size_t i = 0; i < node->as.hnode.nkids; i += 2) {
        Clove *k = node->as.hnode.kids[i];
        if (k == NULL && !node->as.hnode.collision) hamt_scatter(node->as.hnode.kids[i + 1], a);
        else { Clove *e = node->as.hnode.kids[i + 1]; a[e->as.tnode.size] = e; }
    }
}

/* Scratch space for a big map's entries in insertion order: buf when it
 * fits, else a GC-owned int array (*hold), so an error thrown mid-walk
 * leaks nothing. The caller keeps the map and *hold reachable while it
 * reads the array; the entries are reachable through the map. */
#define MAP_ORDER_BUF 64
static Clove *mk_iarray_of(uint32_t n, bool dbl);
static Clove **map_order(Clove *m, Clove **buf, Clove **hold, uint32_t *n) {
    uint32_t cap = m->as.map.count + m->as.map.dead;
    Clove **a = buf;
    *hold = NULL;
    if (cap > MAP_ORDER_BUF) {
        *hold = mk_iarray_of((uint32_t)(((uint64_t)cap * sizeof(Clove *) + 7) / 8), false);
        a = (Clove **)(*hold)->as.iarr.data;
    }
    memset(a, 0, sizeof(Clove *) * cap);
    hamt_scatter(m->as.map.root, a);
    *n = cap;
    return a;
}

/* Visit every entry without allocating: maps in insertion order (k, v), sets
 * in HAMT order (x, x). Stops early when f returns false; returns false then. */
static bool hamt_each(Clove *node, EntryFn f, void *ctx) {
    if (!node) return true;
    if (node->as.hnode.array) {
        for (size_t i = 0; i < 32; i++)
            if (!hamt_each(node->as.hnode.kids[i], f, ctx)) return false;
        return true;
    }
    for (size_t i = 0; i < node->as.hnode.nkids; i += 2) {
        Clove *k = node->as.hnode.kids[i];
        if (k == NULL && !node->as.hnode.collision) {
            if (!hamt_each(node->as.hnode.kids[i + 1], f, ctx)) return false;
        } else if (!f(k, node->as.hnode.kids[i + 1], ctx)) return false;
    }
    return true;
}
static bool map_each(Clove *m, EntryFn f, void *ctx) {
    if (m->tag == CLOVE_SET || (m->tag == CLOVE_THASH && m->as.map.is_set))
        return hamt_each(m->as.map.root, f, ctx);
    if (!m->as.map.count) return true;
    if (!m->as.map.root) {
        Clove *order = m->as.map.order;
        for (uint32_t i = 0; i < order->as.vec.count; i += 2)
            if (!f(order->as.vec.tail[i], order->as.vec.tail[i + 1], ctx)) return false;
        return true;
    }
    Clove *buf[MAP_ORDER_BUF], *hold;
    Clove *volatile keep_m = m;            /* f may collect: keep both alive */
    uint32_t n;
    Clove **a = map_order(m, buf, &hold, &n);
    Clove *volatile keep_hold = hold;
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; i++)
        if (a[i]) ok = f(a[i]->as.tnode.key, a[i]->as.tnode.val, ctx);
    (void)keep_m; (void)keep_hold;
    return ok;
}

/* A removed entry's stamp stays a gap until compaction rebuilds the map.
 * Gaps cost a scratch slot per iteration; compacting copies every entry.
 * Removing the oldest key in a loop (a queue, an LRU cache) makes a gap
 * every time, so let them reach 4x the entries before paying for a copy. */
static bool map_too_dead(Clove *m) {
    return m->as.map.dead > 8 && m->as.map.dead > 4 * (uint64_t)m->as.map.count;
}

/* Rebuild without tombstones (restamps every entry), through a transient. */
static Clove *thash_new(bool set);
static Clove *thash_persist(Clove *th);
static void thash_assoc(Clove *t, Clove *k, Clove *v);
static bool thash_assoc_entry(Clove *k, Clove *v, void *t);
static Clove *map_compact(Clove *m) {
    Clove *t = thash_new(false);
    map_each(m, thash_assoc_entry, t);
    Clove *nm = thash_persist(t);
    nm->meta = m->meta;
    return nm;
}

static Clove *map_dissoc_one(Clove *m, Clove *k) {
    if (!m->as.map.root) {
        size_t at;
        if (!map_small_find(m, k, &at)) return m;
        Clove *o = m->as.map.order;
        size_t n = o->as.vec.count;
        Clove *kv[2 * MAP_SMALL + 2];
        memcpy(kv, o->as.vec.tail, sizeof(Clove *) * at);
        memcpy(kv + at, o->as.vec.tail + at + 2, sizeof(Clove *) * (n - at - 2));
        return map_small_cell(m, kv, n - 2);
    }
    Clove *old = NULL;
    Clove *root = hamt_dissoc(m->as.map.root, 0, clove_hash(k), k, &old);
    if (!old) return m;
    Clove *nm = alloc(CLOVE_MAP);   /* root is stack-rooted here */
    nm->meta = m->meta;
    nm->as.map.count = m->as.map.count - 1;
    if (nm->as.map.count == 0) return nm;            /* empty: no root */
    nm->as.map.root = root;
    /* the newest entry leaves no gap: the next insert reuses its stamp */
    bool last = old->as.tnode.size + 1 == m->as.map.count + m->as.map.dead;
    nm->as.map.dead = m->as.map.dead + (last ? 0 : 1);
    if (map_too_dead(nm)) return map_compact(nm);
    return nm;
}

/* Flatten to a list of (k . v) cons pairs for iteration (print, eq, seq). */
static void hamt_entries(Clove *node, Clove ***t) {
    if (!node) return;
    if (node->as.hnode.array) {
        for (size_t i = 0; i < 32; i++) hamt_entries(node->as.hnode.kids[i], t);
        return;
    }
    for (size_t i = 0; i < node->as.hnode.nkids; i += 2) {
        Clove *k = node->as.hnode.kids[i];
        if (k == NULL && !node->as.hnode.collision) {
            hamt_entries(node->as.hnode.kids[i + 1], t);
        } else {
            **t = mk_cons(mk_cons(k, node->as.hnode.kids[i + 1]), NIL);
            *t = &(**t)->as.cons.tail;
        }
    }
}

/* Maps iterate in insertion order; sets in HAMT order. */
static Clove *map_entry_list(Clove *m) {
    Clove *out = NIL, **t = &out;
    if (m->tag == CLOVE_SET) { hamt_entries(m->as.map.root, &t); return out; }
    if (!m->as.map.count) return NIL;
    if (!m->as.map.root) {
        Clove *order = m->as.map.order;
        for (uint32_t i = 0; i < order->as.vec.count; i += 2) {
            *t = mk_cons(mk_cons(order->as.vec.tail[i], order->as.vec.tail[i + 1]), NIL);
            t = &(*t)->as.cons.tail;
        }
        return out;
    }
    Clove *buf[MAP_ORDER_BUF], *hold;
    Clove *volatile keep_m = m;
    uint32_t n;
    Clove **a = map_order(m, buf, &hold, &n);
    Clove *volatile keep_hold = hold;
    for (uint32_t i = 0; i < n; i++) {
        if (!a[i]) continue;
        *t = mk_cons(mk_cons(a[i]->as.tnode.key, a[i]->as.tnode.val), NIL);
        t = &(*t)->as.cons.tail;
    }
    (void)keep_m; (void)keep_hold;
    return out;
}

/* ── Sets: a HAMT keyed by its elements (each element is its own value) ── */

static Clove *mk_set(void) {
    return alloc(CLOVE_SET);  /* union zeroed: root NULL, count 0 */
}

static Clove *set_conj(Clove *s, Clove *x) {
    bool added = false;
    Clove *root = hamt_assoc(s->as.map.root, 0, clove_hash(x), x, x, HA_KEEP, &added);
    if (root == s->as.map.root) return s;
    Clove *ns = alloc(CLOVE_SET);
    ns->as.map.root = root;
    ns->as.map.count = s->as.map.count + (added ? 1 : 0);
    ns->meta = s->meta;
    return ns;
}

static Clove *set_disj(Clove *s, Clove *x) {
    Clove *removed = NULL;
    Clove *root = hamt_dissoc(s->as.map.root, 0, clove_hash(x), x, &removed);
    if (!removed) return s;
    Clove *ns = alloc(CLOVE_SET);
    ns->as.map.root = root;
    ns->as.map.count = s->as.map.count - 1;
    ns->meta = s->meta;
    return ns;
}

static bool set_contains(Clove *s, Clove *x, Clove **out) {
    if (!s->as.map.root) return false;
    return hamt_find(s->as.map.root, 0, clove_hash(x), x, out);
}

/* Set elements as a list (each HAMT entry's key). */
static Clove *set_element_list(Clove *s) {
    Clove *out = NIL, **t = &out;
    hamt_entries(s->as.map.root, &t);
    for (Clove *l = out; l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
        l->as.cons.head = l->as.cons.head->as.cons.head;  /* (x . x) -> x */
    return out;
}

/* ── transient maps and sets: in-place HAMT edits ──
 * A CLOVE_THASH owns the nodes and entry cells stamped with its edit id
 * (ids are shared with transient vectors and never reused). Anything else
 * is copied once, then owned and edited in place. A kid array always has
 * exactly nkids slots, so the sweep frees it as it would a persistent one. */

static Clove *thamt_own(Clove *node, uint32_t id) {
    if (node->as.hnode.edit_id == id) return node;
    uint16_t nk = node->as.hnode.nkids;
    Clove *n = mk_hnode_nz(node->as.hnode.bitmap, nk, node->as.hnode.collision, node->as.hnode.chash);
    memcpy(n->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * nk);
    n->as.hnode.array = node->as.hnode.array;
    n->as.hnode.edit_id = id;
    return n;
}

/* Swap an owned node's kid array for one with a pair inserted at kids[at]
 * (a, b) or, when a is NULL and b is NULL, removed from kids[at]. No cell is
 * allocated, so no collection can see the node half-changed. */
static void hnode_resize2(Clove *n, size_t at, bool grow, Clove *a, Clove *b) {
    uint16_t nk = n->as.hnode.nkids, nn = (uint16_t)(grow ? nk + 2 : nk - 2);
    Clove **old = n->as.hnode.kids;
    Clove **kids = kids_alloc(nn);
    memcpy(kids, old, sizeof(Clove *) * at);
    if (grow) {
        kids[at] = a; kids[at + 1] = b;
        memcpy(kids + at + 2, old + at, sizeof(Clove *) * (nk - at));
        gc_extra_bytes += 2 * sizeof(Clove *);
    } else {
        memcpy(kids + at, old + at + 2, sizeof(Clove *) * (nk - at - 2));
    }
    n->as.hnode.kids = kids;
    n->as.hnode.nkids = nn;
    kids_free(old, nk);
}

/* keep: a set's conj!, which leaves an element already there alone. */
static Clove *thamt_assoc(Clove *node, uint32_t shift, uint32_t hash, Clove *key,
                         Clove *val, uint32_t id, bool keep, bool *added) {
    if (!node) {
        Clove *n = mk_hnode(1u << ((hash >> shift) & HAMT_MASK), 2, false, 0);
        n->as.hnode.kids[0] = key; n->as.hnode.kids[1] = val;
        n->as.hnode.edit_id = id;
        *added = true;
        return n;
    }
    if (node->as.hnode.array) {
        uint32_t idx = (hash >> shift) & HAMT_MASK;
        Clove *child = node->as.hnode.kids[idx];
        Clove *nc = thamt_assoc(child, shift + HAMT_BITS, hash, key, val, id, keep, added);
        if (nc == child) return node;        /* unchanged, or edited in place */
        Clove *n = thamt_own(node, id);
        n->as.hnode.kids[idx] = nc;
        n->as.hnode.bitmap |= 1u << idx;
        return n;
    }
    if (node->as.hnode.collision) {
        if (hash != node->as.hnode.chash) {   /* push the collision node down a level */
            Clove *wrap = mk_hnode(1u << ((node->as.hnode.chash >> shift) & HAMT_MASK), 2, false, 0);
            wrap->as.hnode.kids[0] = NULL;
            wrap->as.hnode.kids[1] = node;
            wrap->as.hnode.edit_id = id;
            return thamt_assoc(wrap, shift, hash, key, val, id, keep, added);
        }
        for (size_t i = 0; i < node->as.hnode.nkids; i += 2)
            if (clove_eq(node->as.hnode.kids[i], key)) {
                *added = false;
                if (keep) return node;
                Clove *n = thamt_own(node, id);
                n->as.hnode.kids[i + 1] = val;
                return n;
            }
        Clove *n = thamt_own(node, id);
        hnode_resize2(n, n->as.hnode.nkids, true, key, val);
        *added = true;
        return n;
    }
    uint32_t bit = 1u << ((hash >> shift) & HAMT_MASK);
    size_t pos = popcnt32(node->as.hnode.bitmap & (bit - 1));
    if (!(node->as.hnode.bitmap & bit)) {
        if (node->as.hnode.nkids / 2 >= HAMT_ARRAY_MIN && shift + HAMT_BITS < 32) {
            Clove *a = hamt_promote(node, shift, id);
            Clove *c = thamt_assoc(NULL, shift + HAMT_BITS, hash, key, val, id, keep, added);
            a->as.hnode.kids[(hash >> shift) & HAMT_MASK] = c;
            a->as.hnode.bitmap |= bit;
            return a;
        }
        Clove *n = thamt_own(node, id);
        hnode_resize2(n, 2 * pos, true, key, val);
        n->as.hnode.bitmap |= bit;
        *added = true;
        return n;
    }
    Clove *ek = node->as.hnode.kids[2 * pos], *ev = node->as.hnode.kids[2 * pos + 1];
    Clove *n;
    if (!ek) {
        Clove *child = thamt_assoc(ev, shift + HAMT_BITS, hash, key, val, id, keep, added);
        if (child == ev) return node;        /* unchanged, or edited in place */
        n = thamt_own(node, id);
        n->as.hnode.kids[2 * pos + 1] = child;
        return n;
    }
    if (clove_eq(ek, key)) {
        *added = false;
        if (keep) return node;
        n = thamt_own(node, id);
        n->as.hnode.kids[2 * pos + 1] = val;
        return n;
    }
    uint32_t ehash = clove_hash(ek);
    Clove *sub;
    if (ehash == hash) {
        sub = mk_hnode(0, 4, true, hash);
        sub->as.hnode.kids[0] = ek;  sub->as.hnode.kids[1] = ev;
        sub->as.hnode.kids[2] = key; sub->as.hnode.kids[3] = val;
    } else {
        sub = hamt_two(shift + HAMT_BITS, ehash, ek, ev, hash, key, val);
    }
    n = thamt_own(node, id);
    n->as.hnode.kids[2 * pos + 1] = sub;
    n->as.hnode.kids[2 * pos] = NULL;
    *added = true;
    return n;
}

/* Returns the new subtree (NULL once empty). */
static Clove *thamt_dissoc(Clove *node, uint32_t shift, uint32_t hash, Clove *key,
                          uint32_t id, Clove **removed) {
    *removed = NULL;
    if (!node) return NULL;
    if (node->as.hnode.array) {
        uint32_t idx = (hash >> shift) & HAMT_MASK;
        Clove *child = node->as.hnode.kids[idx];
        Clove *nc = thamt_dissoc(child, shift + HAMT_BITS, hash, key, id, removed);
        if (!*removed || nc == child) return node;
        if (!nc && popcnt32(node->as.hnode.bitmap) - 1 <= HAMT_PACK_MAX)
            return hamt_pack(node, idx, id);
        Clove *n = thamt_own(node, id);
        n->as.hnode.kids[idx] = nc;
        if (!nc) n->as.hnode.bitmap &= ~(1u << idx);
        return n;
    }
    if (node->as.hnode.collision) {
        if (hash != node->as.hnode.chash) return node;
        for (size_t i = 0; i < node->as.hnode.nkids; i += 2)
            if (clove_eq(node->as.hnode.kids[i], key)) {
                *removed = node->as.hnode.kids[i + 1];
                if (node->as.hnode.nkids == 2) return NULL;
                Clove *n = thamt_own(node, id);
                hnode_resize2(n, i, false, NULL, NULL);
                return n;
            }
        return node;
    }
    uint32_t bit = 1u << ((hash >> shift) & HAMT_MASK);
    if (!(node->as.hnode.bitmap & bit)) return node;
    size_t pos = popcnt32(node->as.hnode.bitmap & (bit - 1));
    Clove *ek = node->as.hnode.kids[2 * pos], *ev = node->as.hnode.kids[2 * pos + 1];
    Clove *child = NULL;
    if (ek) {
        if (!clove_eq(ek, key)) return node;
        *removed = ev;
    } else {
        child = thamt_dissoc(ev, shift + HAMT_BITS, hash, key, id, removed);
        if (!*removed) return node;
        if (child == ev) return node;     /* edited in place below us */
    }
    if (child == NULL && node->as.hnode.nkids == 2) return NULL;
    Clove *n = thamt_own(node, id);
    if (child) {
        n->as.hnode.kids[2 * pos + 1] = child;
    } else {
        hnode_resize2(n, 2 * pos, false, NULL, NULL);
        n->as.hnode.bitmap &= ~bit;
    }
    return n;
}

static Clove *as_thash(Clove *t, const char *what) {
    if (t == NIL || t->tag != CLOVE_THASH) return NULL;
    if (!t->as.map.alive) clove_error("%s: transient used after persistent!", what);
    return t;
}

/* Copy a persistent result's representation into the transient (small maps
 * and compaction go through the persistent code). */
static void thash_take(Clove *t, Clove *m) {
    if (m == t) return;
    t->as.map.root = m->as.map.root;
    t->as.map.order = m->as.map.order;
    t->as.map.count = m->as.map.count;
    t->as.map.dead = m->as.map.dead;
}

static void thash_assoc(Clove *t, Clove *k, Clove *v) {
    uint32_t id = t->as.map.edit_id, h = clove_hash(k);
    bool added = false;
    if (t->as.map.is_set) {
        t->as.map.root = thamt_assoc(t->as.map.root, 0, h, k, k, id, true, &added);
        if (added) t->as.map.count++;
        return;
    }
    if (!t->as.map.root) { thash_take(t, map_assoc(t, k, v)); return; }
    Clove *old, *ent;
    if (hamt_find(t->as.map.root, 0, h, k, &old)) {
        if (old->as.tnode.edit == id) { old->as.tnode.val = v; return; }
        if (old->as.tnode.val == v) return;
        ent = mk_mentry(old->as.tnode.key, v, old->as.tnode.size);
    } else {
        ent = mk_mentry(k, v, t->as.map.count + t->as.map.dead);
    }
    ent->as.tnode.edit = id;
    t->as.map.root = thamt_assoc(t->as.map.root, 0, h, k, ent, id, false, &added);
    if (added) t->as.map.count++;
}

static bool thash_assoc_entry(Clove *k, Clove *v, void *t) {
    thash_assoc((Clove *)t, k, v);
    return true;
}

static uint32_t tvec_next_edit;

static Clove *thash_new(bool set) {
    Clove *t = alloc(CLOVE_THASH);
    t->as.map.is_set = set;
    t->as.map.edit_id = tvec_next_edit++;
    t->as.map.alive = true;
    if (tvec_next_edit == 0) clove_error("transient: edit ids exhausted");
    return t;
}

/* persistent!: the transient dies, its nodes become the map's. */
static Clove *thash_persist(Clove *th) {
    th->as.map.alive = false;
    Clove *m = alloc(th->as.map.is_set ? CLOVE_SET : CLOVE_MAP);
    m->as.map.root = th->as.map.root;
    m->as.map.order = th->as.map.order;
    m->as.map.count = th->as.map.count;
    m->as.map.dead = th->as.map.dead;
    return m;
}

static void thash_dissoc(Clove *t, Clove *k) {
    if (!t->as.map.is_set && !t->as.map.root) { thash_take(t, map_dissoc_one(t, k)); return; }
    Clove *old = NULL;   /* the removed entry cell (a set's element) */
    Clove *root = thamt_dissoc(t->as.map.root, 0, clove_hash(k), k, t->as.map.edit_id, &old);
    if (!old) return;
    t->as.map.root = root;
    t->as.map.count--;
    if (t->as.map.is_set) return;
    if (t->as.map.count == 0) { t->as.map.root = NULL; t->as.map.dead = 0; return; }
    if (old->as.tnode.size + 1 != t->as.map.count + 1 + t->as.map.dead) t->as.map.dead++;
    if (map_too_dead(t)) thash_take(t, map_compact(t));
}

/* ───── Persistent vectors ───────────────────────────────────────────── */

/* Clojure-style: a 32-way trie indexed by position bits plus a tail array
 * holding the last ≤32 elements. conj is amortized O(1) (tail copy); every
 * 32nd conj pushes the tail into the trie as a leaf by path copying.
 * Trie nodes reuse CLOVE_HNODE with 32 fixed kid slots (bitmap unused). */

static size_t vec_len(Clove *v) { return v->as.vec.count; }

static size_t vec_tailoff(Clove *v) {
    uint32_t cnt = v->as.vec.bcount ? v->as.vec.bcount : v->as.vec.count;
    return cnt < 32 ? 0 : ((size_t)((cnt - 1) >> 5)) << 5;
}

static Clove *vec_nth(Clove *v, size_t i) {
    if (i >= v->as.vec.count) clove_error_cls("IndexOutOfBoundsException", "index %zu out of bounds for length %u", i, v->as.vec.count);
    i += v->as.vec.off;                       /* 0 unless a subvec slice */
    size_t off = vec_tailoff(v);
    if (i >= off) return v->as.vec.tail[i - off];
    Clove *node = v->as.vec.root;
    for (int level = v->as.vec.shift; level > 0; level -= 5)
        node = node->as.hnode.kids[(i >> level) & 31];
    return node->as.hnode.kids[i & 31];
}

static Clove *vec_node32(void) { return mk_hnode(0, 32, false, 0); }

/* Fresh vector cell sharing v's tree but with its own (copied) tail. */
static Clove *vec_cell(Clove *root, uint8_t shift, uint32_t count,
                      Clove **tail_src, uint8_t taillen, Clove *append) {
    Clove *nv = alloc(CLOVE_VECTOR);  /* union zeroed: safe if GC fires below */
    uint8_t n = (uint8_t)(taillen + (append ? 1 : 0));
    nv->as.vec.tail = tail_alloc(n);
    if (taillen) memcpy(nv->as.vec.tail, tail_src, sizeof(Clove *) * taillen);
    if (append) nv->as.vec.tail[taillen] = append;
    nv->as.vec.taillen = n;
    nv->as.vec.root = root;
    nv->as.vec.shift = shift;
    nv->as.vec.count = count;
    return nv;
}

/* The empty vector is a shared singleton, like Clojure's PersistentVector/
 * EMPTY: `[]`, (vector), (empty v), (persistent! (transient [])) all return
 * the same cell, so (identical? x []) works as an emptiness test (specter's
 * terminal* relies on it). Never write to it — vec_with_meta copies. */
static Clove *mk_empty_vec(void) {
    return EMPTY_VEC ? EMPTY_VEC : vec_cell(NULL, 0, 0, NULL, 0, NULL);
}

/* Attach metadata to a just-built vector; a non-NULL meta on the empty
 * singleton takes a private copy (EMPTY.withMeta semantics). */
static Clove *vec_with_meta(Clove *nv, Clove *meta) {
    if (nv != EMPTY_VEC) { nv->meta = meta; return nv; }
    if (!meta) return nv;
    Clove *c = vec_cell(NULL, 0, 0, NULL, 0, NULL);
    c->meta = meta;
    return c;
}

static Clove *vec_newpath(int level, Clove *node) {
    while (level > 0) {
        Clove *wrap = vec_node32();  /* node stays stack-rooted */
        wrap->as.hnode.kids[0] = node;
        node = wrap;
        level -= 5;
    }
    return node;
}

static Clove *vec_pushtail(int level, Clove *parent, Clove *tailnode, uint32_t cnt) {
    size_t subidx = ((cnt - 1) >> level) & 31;
    Clove *newchild;
    if (level == 5) {
        newchild = tailnode;
    } else {
        Clove *child = parent->as.hnode.kids[subidx];
        newchild = child ? vec_pushtail(level - 5, child, tailnode, cnt)
                         : vec_newpath(level - 5, tailnode);
    }
    Clove *ret = vec_node32();  /* newchild computed first: stack-rooted */
    memcpy(ret->as.hnode.kids, parent->as.hnode.kids, sizeof(Clove *) * 32);
    ret->as.hnode.kids[subidx] = newchild;
    return ret;
}

static Clove *prim_transient(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_conj_bang(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_persistent_bang(CloveEnv *env, Clove **argv, int nargs);

/* A plain vector with a slice's elements (and meta): what conj/assoc/
 * transient work on. O(n), as in building any vector. */
static Clove *vec_flatten(Clove *v) {
    if (!v->as.vec.bcount) return v;
    Clove *a[2] = { mk_empty_vec(), NULL };
    Clove *t = prim_transient(NULL, a, 1);
    for (size_t i = 0; i < v->as.vec.count; i++) {
        a[0] = t; a[1] = vec_nth(v, i);
        prim_conj_bang(NULL, a, 2);
    }
    a[0] = t;
    return vec_with_meta(prim_persistent_bang(NULL, a, 1), v->meta);
}

/* (subvec v start end) as an O(1) slice sharing v's trie. */
static Clove *vec_slice(Clove *v, size_t start, size_t end) {
    if (start == end) return mk_empty_vec();
    Clove *volatile keep = v;   /* vec_cell allocates holding only v's tail pointer */
    (void)keep;
    uint32_t off = v->as.vec.off, bcount = v->as.vec.bcount;
    if (!bcount) bcount = v->as.vec.count;      /* slicing a plain vector */
    Clove *nv = vec_cell(v->as.vec.root, v->as.vec.shift, (uint32_t)(end - start),
                         v->as.vec.tail, v->as.vec.taillen, NULL);
    nv->as.vec.off = off + (uint32_t)start;
    nv->as.vec.bcount = bcount;
    return nv;
}

/* The plain vector a slice is a window on. */
static Clove *vec_backing(Clove *v) {
    return vec_cell(v->as.vec.root, v->as.vec.shift, v->as.vec.bcount,
                    v->as.vec.tail, v->as.vec.taillen, NULL);
}

static Clove *vec_conj1(Clove *v, Clove *x) {
    uint32_t len = v->as.vec.count, off = v->as.vec.off;
    /* A slice writes the slot after its end in the backing, so a queue
     * (subvec 1 + conj) is O(1). Once the unused part far outweighs what is
     * left, flatten instead: that releases it, at amortized O(1). */
    if (v->as.vec.bcount && v->as.vec.bcount - len <= 4 * len + 128) {
        Clove *nv = vec_assoc_idx(vec_backing(v), off + len, x);
        nv->as.vec.bcount = nv->as.vec.count;
        nv->as.vec.off = off;
        nv->as.vec.count = len + 1;
        nv->meta = v->meta;
        return nv;
    }
    if (v->as.vec.bcount) v = vec_flatten(v);
    uint32_t cnt = v->as.vec.count;
    if (cnt - vec_tailoff(v) < 32) {  /* room in tail: the cheap path */
        Clove *nv = vec_cell(v->as.vec.root, v->as.vec.shift, cnt + 1,
                            v->as.vec.tail, v->as.vec.taillen, x);
        nv->meta = v->meta;
        return nv;
    }
    /* Tail full: push it into the trie as a leaf. */
    Clove *leaf = vec_node32();
    memcpy(leaf->as.hnode.kids, v->as.vec.tail, sizeof(Clove *) * 32);
    Clove *newroot;
    uint8_t newshift = v->as.vec.shift;
    if (v->as.vec.root == NULL) {
        newroot = leaf;             /* first leaf IS the root (shift 0) */
        newshift = 0;
    } else if ((cnt >> 5) > (1u << v->as.vec.shift)) {
        Clove *path = vec_newpath(v->as.vec.shift, leaf);
        newroot = vec_node32();
        newroot->as.hnode.kids[0] = v->as.vec.root;
        newroot->as.hnode.kids[1] = path;
        newshift = (uint8_t)(v->as.vec.shift + 5);
    } else {
        newroot = vec_pushtail(v->as.vec.shift, v->as.vec.root, leaf, cnt);
    }
    Clove *nv = vec_cell(newroot, newshift, cnt + 1, &x, 0, x); /* tail = [x] */
    nv->meta = v->meta;
    return nv;
}

static Clove *vec_doassoc(int level, Clove *node, size_t i, Clove *x) {
    Clove *newchild = NULL;
    size_t subidx;
    if (level == 0) {
        subidx = i & 31;
    } else {
        subidx = (i >> level) & 31;
        newchild = vec_doassoc(level - 5, node->as.hnode.kids[subidx], i, x);
    }
    Clove *ret = vec_node32();
    memcpy(ret->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * 32);
    ret->as.hnode.kids[subidx] = level == 0 ? x : newchild;
    return ret;
}

static Clove *vec_assoc_idx(Clove *v, size_t i, Clove *x) {
    if (v->as.vec.bcount) v = vec_flatten(v);
    uint32_t cnt = v->as.vec.count;
    if (i == cnt) return vec_conj1(v, x);  /* assoc at len appends */
    if (i > cnt) clove_error_cls("IndexOutOfBoundsException", "assoc: index %zu out of bounds for length %u", i, cnt);
    size_t off = vec_tailoff(v);
    if (i >= off) {
        Clove *nv = vec_cell(v->as.vec.root, v->as.vec.shift, cnt,
                            v->as.vec.tail, v->as.vec.taillen, NULL);
        nv->as.vec.tail[i - off] = x;
        nv->meta = v->meta;
        return nv;
    }
    Clove *newroot = vec_doassoc(v->as.vec.shift, v->as.vec.root, i, x);
    Clove *nv = vec_cell(newroot, v->as.vec.shift, cnt,
                        v->as.vec.tail, v->as.vec.taillen, NULL);
    nv->meta = v->meta;
    return nv;
}

/* (clove/vec-push-front* v x): v with x before it, amortized O(1). A slice
 * writes the slot before its start; with none free, rebuild with room. */
static Clove *prim_vec_push_front(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    uint32_t len = v->as.vec.count, off = v->as.vec.off;
    Clove *b;
    if (v->as.vec.bcount && off) {
        b = vec_backing(v);
    } else {
        off = len + 32;
        Clove *a[2] = { mk_empty_vec(), NULL };
        Clove *t = prim_transient(NULL, a, 1);
        for (uint32_t i = 0; i < off + len; i++) {
            a[0] = t; a[1] = i < off ? NIL : vec_nth(v, i - off);
            prim_conj_bang(NULL, a, 2);
        }
        a[0] = t;
        b = prim_persistent_bang(NULL, a, 1);
    }
    return vec_slice(vec_assoc_idx(b, off - 1, argv[1]), off - 1, off + len);
}

/* ── transient vectors: in-place edits behind transient/persistent! ──
 * Node ownership by monotonically increasing edit id (never reused, so a
 * pool-recycled cell can't inherit ownership of someone else's nodes). A
 * node is copied at most once per transient, then mutated freely. */

static uint32_t tvec_next_edit = 1;

static Clove *tvec_ensure_owned(Clove *node, uint32_t id) {
    if (node->as.hnode.edit_id == id) return node;
    Clove *copy = vec_node32();
    memcpy(copy->as.hnode.kids, node->as.hnode.kids, sizeof(Clove *) * 32);
    copy->as.hnode.edit_id = id;
    return copy;
}

static Clove *as_tvec(Clove *v, const char *what) {
    if (v == NIL || v->tag != CLOVE_TVEC) clove_error("%s: not a transient", what);
    if (!v->as.vec.alive) clove_error("%s: transient used after persistent!", what);
    return v;
}

static Clove *prim_transient(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    if (v != NIL && (v->tag == CLOVE_MAP || v->tag == CLOVE_SET)) {
        /* no meta: persistent! of a map or set has none, as on the JVM */
        Clove *t = thash_new(v->tag == CLOVE_SET);
        t->as.map.root = v->as.map.root;      /* shared until first owned copy */
        t->as.map.order = v->as.map.order;
        t->as.map.count = v->as.map.count;
        t->as.map.dead = v->as.map.dead;
        return t;
    }
    if (v == NIL || v->tag != CLOVE_VECTOR)
        clove_error("transient: unsupported collection");
    if (v->as.vec.bcount) v = vec_flatten(v);
    Clove *t = alloc(CLOVE_TVEC);
    t->as.vec.tail = chunk32_alloc();   /* private, mutable, full capacity */
    memset(t->as.vec.tail, 0, sizeof(Clove *) * 32);
    memcpy(t->as.vec.tail, v->as.vec.tail, sizeof(Clove *) * v->as.vec.taillen);
    t->as.vec.root = v->as.vec.root;    /* shared until first owned copy */
    t->as.vec.count = v->as.vec.count;
    t->as.vec.shift = v->as.vec.shift;
    t->as.vec.taillen = v->as.vec.taillen;
    t->as.vec.edit_id = tvec_next_edit++;
    t->as.vec.alive = true;
    t->meta = v->meta;          /* carried through the transient roundtrip */
    if (tvec_next_edit == 0) clove_error("transient: edit ids exhausted");
    return t;
}

static void need_nargs(int nargs, int want, const char *what);
/* (clove/editable? x): would Clojure's into/transient take x? Vectors, hash
 * sets and hash maps, but not records and deftypes (maps with :clove/type). */
static Clove *prim_editable_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 1, "clove/editable?");
    Clove *x = argv[0];
    if (x == NIL) return FALSE;
    if (x->tag == CLOVE_VECTOR || x->tag == CLOVE_SET) return TRUE;
    if (x->tag != CLOVE_MAP) return FALSE;
    static Clove *KW_TYPE;
    if (!KW_TYPE) KW_TYPE = mk_kw(intern("clove/type", 10));
    return mk_bool(!map_find(x, KW_TYPE, NULL));
}

static Clove *prim_persistent_bang(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *th = as_thash(argv[0], "persistent!");
    if (th) return thash_persist(th);
    if (argv[0] != NIL && argv[0]->tag == CLOVE_IARRAY) {   /* array -> vector copy */
        Clove *arr = argv[0], *v = mk_empty_vec();
        for (uint32_t i = 0; i < arr->as.iarr.n; i++) v = vec_conj1(v, iarr_get(arr, i));
        return v;
    }
    Clove *t = as_tvec(argv[0], "persistent!");
    t->as.vec.alive = false;            /* invalidate further edits */
    Clove *nv = t->as.vec.count == 0 ? mk_empty_vec()
             : vec_cell(t->as.vec.root, t->as.vec.shift, t->as.vec.count,
                        t->as.vec.tail, t->as.vec.taillen, NULL);
    return vec_with_meta(nv, t->meta);
}

static Clove *tvec_pushtail(int level, Clove *parent, Clove *tailnode,
                           uint32_t cnt, uint32_t id) {
    Clove *p = tvec_ensure_owned(parent, id);
    size_t subidx = ((cnt - 1) >> level) & 31;
    if (level == 5) {
        p->as.hnode.kids[subidx] = tailnode;
    } else {
        Clove *child = p->as.hnode.kids[subidx];
        p->as.hnode.kids[subidx] = child
            ? tvec_pushtail(level - 5, child, tailnode, cnt, id)
            : vec_newpath(level - 5, tailnode);
    }
    return p;
}

static Clove *prim_conj_bang(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs == 0) { Clove *e = mk_empty_vec(); return prim_transient(env, &e, 1); }
    if (nargs == 1) return argv[0];
    Clove *th = as_thash(argv[0], "conj!");
    if (th) {
        Clove *x = argv[1];
        if (th->as.map.is_set) thash_assoc(th, x, x);
        else if (x == NIL) { /* no-op */ }
        else if (x->tag == CLOVE_VECTOR && vec_len(x) == 2)
            thash_assoc(th, vec_nth(x, 0), vec_nth(x, 1));
        else if (x->tag == CLOVE_MAP)
            map_each(x, thash_assoc_entry, th);
        else if (x->tag == CLOVE_LIST || x->tag == CLOVE_LAZY) {
            Clove *s = to_seq(x);
            if (s == NIL || s->as.cons.tail == NIL)
                clove_error("conj! on map: expected a [k v] entry or a map");
            thash_assoc(th, s->as.cons.head, s->as.cons.tail->as.cons.head);
        } else clove_error("conj! on map: expected a [k v] entry or a map");
        return th;
    }
    Clove *t = as_tvec(argv[0], "conj!");
    Clove *x = argv[1];
    uint32_t cnt = t->as.vec.count;
    if (cnt - vec_tailoff(t) < 32) {            /* in-place: zero alloc */
        t->as.vec.tail[t->as.vec.taillen++] = x;
        t->as.vec.count = cnt + 1;
        return t;
    }
    Clove *leaf = vec_node32();                  /* tail becomes an owned leaf */
    memcpy(leaf->as.hnode.kids, t->as.vec.tail, sizeof(Clove *) * 32);
    leaf->as.hnode.edit_id = t->as.vec.edit_id;
    if (t->as.vec.root == NULL) {
        t->as.vec.root = leaf;
        t->as.vec.shift = 0;
    } else if ((cnt >> 5) > (1u << t->as.vec.shift)) {
        Clove *path = vec_newpath(t->as.vec.shift, leaf);
        Clove *newroot = vec_node32();
        newroot->as.hnode.edit_id = t->as.vec.edit_id;
        newroot->as.hnode.kids[0] = t->as.vec.root;
        newroot->as.hnode.kids[1] = path;
        t->as.vec.root = newroot;
        t->as.vec.shift = (uint8_t)(t->as.vec.shift + 5);
    } else {
        t->as.vec.root = tvec_pushtail(t->as.vec.shift, t->as.vec.root,
                                       leaf, cnt, t->as.vec.edit_id);
    }
    t->as.vec.tail[0] = x;                      /* reuse the tail buffer */
    t->as.vec.taillen = 1;
    t->as.vec.count = cnt + 1;
    return t;
}

/* Remove the trie's last leaf (the one holding index cnt-2), copying only
 * nodes this transient doesn't own yet. NULL when the subtree empties.
 * Clojure's TransientVector.popTail; level counts down to 5 (the level whose
 * kids are leaves). */
static Clove *tvec_poptail(int level, Clove *node, uint32_t cnt, uint32_t id) {
    size_t sub = ((size_t)(cnt - 2) >> level) & 31;
    Clove *p;
    if (level > 5) {
        Clove *child = tvec_poptail(level - 5, node->as.hnode.kids[sub], cnt, id);
        if (child == NULL && sub == 0) return NULL;
        p = tvec_ensure_owned(node, id);
        p->as.hnode.kids[sub] = child;
        return p;
    }
    if (sub == 0) return NULL;
    p = tvec_ensure_owned(node, id);
    p->as.hnode.kids[sub] = NULL;
    return p;
}

static Clove *prim_pop_bang(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *t = as_tvec(argv[0], "pop!");
    uint32_t cnt = t->as.vec.count;
    if (cnt == 0) clove_error_cls("IllegalStateException", "Can't pop empty vector");
    if (cnt == 1 || t->as.vec.taillen > 1) {     /* in-place: shrink the tail */
        t->as.vec.tail[--t->as.vec.taillen] = NULL;
        t->as.vec.count = cnt - 1;
        if (cnt == 1) { t->as.vec.root = NULL; t->as.vec.shift = 0; }
        return t;
    }
    /* the tail empties: the trie's last leaf becomes the new (full) tail */
    Clove *leaf = t->as.vec.root;
    for (int level = t->as.vec.shift; level > 0; level -= 5)
        leaf = leaf->as.hnode.kids[((size_t)(cnt - 2) >> level) & 31];
    memcpy(t->as.vec.tail, leaf->as.hnode.kids, sizeof(Clove *) * 32);
    t->as.vec.taillen = 32;
    Clove *root = NULL;
    uint8_t shift = t->as.vec.shift;
    if (shift > 0) {
        root = tvec_poptail(shift, t->as.vec.root, cnt, t->as.vec.edit_id);
        /* collapse a root left with one child, down to a bare leaf (shift 0),
         * which is the shape conj! builds for a vector of 33..64 elements */
        while (root != NULL && shift > 0 && root->as.hnode.kids[1] == NULL) {
            root = root->as.hnode.kids[0];
            shift = (uint8_t)(shift - 5);
        }
    }
    if (root == NULL) shift = 0;
    t->as.vec.root = root;
    t->as.vec.shift = shift;
    t->as.vec.count = cnt - 1;
    return t;
}

static int64_t as_int(Clove *v, const char *what);

/* Natives get argv straight off the vstack: slots past nargs hold stale
 * values, so an under-arity call must fail before reading them. */
static void need_nargs(int nargs, int want, const char *what) {
    if (nargs < want) clove_error("wrong number of args (%d) passed to %s", nargs, what);
}

static Clove *prim_assoc_bang(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 3, "assoc!");
    if (argv[0] != NIL && argv[0]->tag == CLOVE_IARRAY) {
        Clove *arr = argv[0];
        int64_t i = as_int(argv[1], "assoc!");
        if (i < 0 || i >= (int64_t)arr->as.iarr.n)
            clove_error_cls("IndexOutOfBoundsException", "assoc!: index %lld out of bounds for length %u", (long long)i, arr->as.iarr.n);
        iarr_set(arr, i, argv[2], "assoc!");
        return arr;
    }
    (void)env;
    Clove *th = as_thash(argv[0], "assoc!");
    if (th) {
        if (th->as.map.is_set) clove_error("assoc!: can't assoc on a transient set");
        if ((nargs - 1) % 2 != 0) clove_error("assoc! needs key-value pairs");
        for (int i = 1; i < nargs; i += 2) thash_assoc(th, argv[i], argv[i + 1]);
        return th;
    }
    Clove *t = as_tvec(argv[0], "assoc!");
    size_t i = (size_t)as_int(argv[1], "assoc!");
    Clove *x = argv[2];
    uint32_t cnt = t->as.vec.count;
    if (i == cnt) { Clove *cargs[2] = {t, x}; return prim_conj_bang(env, cargs, 2); }
    if (i > cnt) clove_error_cls("IndexOutOfBoundsException", "assoc!: index %zu out of bounds for length %u", i, cnt);
    size_t off = vec_tailoff(t);
    if (i >= off) {                              /* in-place: zero alloc */
        t->as.vec.tail[i - off] = x;
        return t;
    }
    uint32_t id = t->as.vec.edit_id;
    Clove *node = t->as.vec.root = tvec_ensure_owned(t->as.vec.root, id);
    for (int level = t->as.vec.shift; level > 0; level -= 5) {
        size_t sub = (i >> level) & 31;
        Clove *child = tvec_ensure_owned(node->as.hnode.kids[sub], id);
        node->as.hnode.kids[sub] = child;        /* owned: safe to mutate */
        node = child;
    }
    node->as.hnode.kids[i & 31] = x;
    return t;
}

/* dissoc! / disj! */
static Clove *thash_remove_bang(Clove **argv, int nargs, bool set, const char *what) {
    need_nargs(nargs, 1, what);
    Clove *th = as_thash(argv[0], what);
    if (!th || th->as.map.is_set != set)
        clove_error("%s: expected a transient %s, got %s", what, set ? "set" : "map", val_desc(argv[0]));
    for (int i = 1; i < nargs; i++) thash_dissoc(th, argv[i]);
    return th;
}
static Clove *prim_dissoc_bang(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return thash_remove_bang(argv, nargs, false, "dissoc!");
}
static Clove *prim_disj_bang(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return thash_remove_bang(argv, nargs, true, "disj!");
}

/* ── frequencies and group-by ──
 * Natives so the input is walked with seq1_slot, like reduce, and the
 * consumed part of a lazy seq can be collected as they go (a defn's `coll`
 * local would pin it all), and so each step is a lookup and an in-place
 * update instead of a get, an assoc! and a closure call. */

/* The value slot of k in a transient map that the caller built from empty:
 * its entry cells and small-map order vector are private, so the slot can be
 * written in place. NULL when k is absent. */
static Clove **thash_private_slot(Clove *t, Clove *k) {
    if (!t->as.map.root) {
        size_t at;
        return map_small_find(t, k, &at) ? &t->as.map.order->as.vec.tail[at + 1] : NULL;
    }
    Clove *ent;
    return hamt_find(t->as.map.root, 0, clove_hash(k), k, &ent) ? &ent->as.tnode.val : NULL;
}

static Binding *root_find(CloveEnv *root, const char *name, const char *home_ns,
                          bool public_only);
/* A deftype or record reduces through its own methods: leave it to the
 * prelude's reduce-based definition, clove/<name>-reduce. */
static Clove *builder_fallback(CloveEnv *env, const char *name, Clove **argv, int nargs) {
    Clove *coll = argv[nargs - 1];
    static Clove *KW_TYPE;
    if (!KW_TYPE) KW_TYPE = mk_kw(intern("clove/type", 10));
    if (coll == NIL || coll->tag != CLOVE_MAP || !map_find(coll, KW_TYPE, NULL)) return NULL;
    Binding *b = root_find(env_root(env), intern(name, strlen(name)), NULL, false);
    if (!b) clove_error("%s is not defined", name);
    return apply(env, b->value, argv, nargs);
}

static Clove *prim_frequencies(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 1, "frequencies");
    Clove *r = builder_fallback(env, "clove/frequencies-reduce", argv, 1);
    if (r) return r;
    Clove *t = thash_new(false);
    for (Clove *l = seq1_slot(&argv[0]); l != NIL; argv[0] = l->as.cons.tail, l = seq1_slot(&argv[0])) {
        Clove *x = l->as.cons.head, **slot = thash_private_slot(t, x);
        if (slot) {
            Clove *n = mk_int((*slot)->as.i + 1);   /* allocate, then store */
            *slot = n;
        } else thash_assoc(t, x, mk_int(1));
    }
    return thash_persist(t);
}

static Clove *prim_group_by(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "group-by");
    Clove *r = builder_fallback(env, "clove/group-by-reduce", argv, 2);
    if (r) return r;
    Clove *f = argv[0], *t = thash_new(false), *empty = mk_empty_vec();
    /* groups are transient vectors while the map is built */
    for (Clove *l = seq1_slot(&argv[1]); l != NIL; argv[1] = l->as.cons.tail, l = seq1_slot(&argv[1])) {
        Clove *x = l->as.cons.head;
        Clove *k = apply(env, f, &x, 1);
        Clove **slot = thash_private_slot(t, k);
        Clove *two[2] = { slot ? *slot : prim_transient(env, &empty, 1), x };
        prim_conj_bang(env, two, 2);
        if (!slot) thash_assoc(t, k, two[0]);
    }
    /* then each becomes persistent in place: no assoc can reorder or copy */
    if (!t->as.map.root) {
        Clove *o = t->as.map.order;
        for (uint32_t i = 1; o && i < o->as.vec.count; i += 2) {
            Clove *v = prim_persistent_bang(env, &o->as.vec.tail[i], 1);
            o->as.vec.tail[i] = v;
        }
    } else {
        Clove *buf[MAP_ORDER_BUF], *hold;
        uint32_t n;
        Clove **a = map_order(t, buf, &hold, &n);
        Clove *volatile keep_hold = hold;
        for (uint32_t i = 0; i < n; i++)
            if (a[i]) {
                Clove *v = prim_persistent_bang(env, &a[i]->as.tnode.val, 1);
                a[i]->as.tnode.val = v;
            }
        (void)keep_hold;
    }
    return thash_persist(t);
}

/* Build a vector from a C array (small n — entry pairs, literals). */
static Clove *mk_vector(Clove **items, size_t n) {
    Clove *v = mk_empty_vec();
    for (size_t i = 0; i < n; i++) v = vec_conj1(v, items[i]);
    return v;
}

static Clove *cell_alloc(bool zero) {
    maybe_gc();
    Clove *c;
    if (cell_freelist) {
        c = cell_freelist;
        cell_freelist = c->as.cons.head;
    } else {
        if (!cell_blocks || cell_blocks->used == CELL_BLOCK_N) {
            CellBlock *b = cell_block_new();
            if (!b) clove_error("out of memory");
            b->used = 0;
            b->next = cell_blocks;
            cell_blocks = b;
        }
        c = &cell_blocks->cells[cell_blocks->used++];
    }
    /* Zeroing keeps half-built cells safe to mark/sweep. Leaf tags (ints,
     * doubles) have no owned pointers and no children, so their callers
     * skip it — they overwrite the value slot immediately. */
    if (zero) memset(&c->as, 0, sizeof c->as);
    c->gcmark = 0;
    c->meta = NULL;
    return c;
}

static CloveEnv *env_alloc(void) {
    maybe_gc();
    CloveEnv *e;
    if (env_freelist) {
        e = env_freelist;
        env_freelist = e->parent;
    } else {
        if (!env_blocks || env_blocks->used == ENV_BLOCK_N) {
            EnvBlock *b = malloc(sizeof *b);
            if (!b) clove_error("out of memory");
            b->used = 0;
            b->next = env_blocks;
            env_blocks = b;
        }
        e = &env_blocks->envs[env_blocks->used++];
    }
    e->bindings = NULL;
    e->parent = NULL;
    e->gcmark = 0;
    e->gcfree = 0;
    e->nslots = 0;
    return e;
}

/* ───── Argument validation helpers ──────────────────────────────────── */

static void need_args(Clove *rest, size_t n, const char *what) {
    if (list_len(rest) < n)
        clove_error("%s: expected at least %zu argument%s", what, n, n == 1 ? "" : "s");
}

static const char *sym_name(Clove *v, const char *what) {
    if (v == NULL || v->tag != CLOVE_SYMBOL) clove_error("%s: expected a symbol", what);
    return v->as.sym;
}

/* ── Var metadata ──
 * Var cells are fresh per (var x), so a var's own metadata lives here, keyed
 * by the stored (qualified, interned) binding name: what def found on its
 * name (^:foo, ^{:test f}, a defn attr-map) plus alter-meta!/reset-meta!.
 * A GC root (gc_collect). (meta #'x) merges it over the synthesized
 * :name/:ns/:doc/:arglists. */

/* Record def-time metadata for `qual`; a redef without any clears it
 * (Clojure resets a var's metadata on redef). */
static void var_meta_on_def(const char *qual, Clove *m) {
    Clove *key = mk_sym(qual);
    if (m != NIL) g_var_meta = map_assoc(g_var_meta ? g_var_meta : mk_map(), key, m);
    else if (g_var_meta && map_find(g_var_meta, key, NULL)) g_var_meta = map_dissoc_one(g_var_meta, key);
}

/* An exact integer as int64: a Long, or a BigInt whose value fits. BigInts
 * are sticky (1N stays a BigInt), so every integer position -- indices,
 * counts, vector keys, comparator results -- must accept the small ones the
 * way the JVM's Util.isInteger + intValue do. False for anything else. */
static bool int_value(Clove *v, int64_t *out) {
    if (v == NULL || v == NIL) return false;
    if (v->tag == CLOVE_INT) { *out = v->as.i; return true; }
    if (v->tag != CLOVE_BIGINT || v->as.big.n > 2) return false;
    uint64_t u = v->as.big.n == 0 ? 0 : v->as.big.mag[0] |
                 (v->as.big.n == 2 ? (uint64_t)v->as.big.mag[1] << 32 : 0);
    if (v->as.big.sign >= 0) {
        if (u > (uint64_t)INT64_MAX) return false;
        *out = (int64_t)u; return true;
    }
    if (u > (uint64_t)INT64_MAX + 1) return false;
    *out = u == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)u;
    return true;
}
/* An in-range BigInt as the equivalent Long; anything else unchanged. For
 * representations that store integer parts (ratio num/den, a decimal's
 * unscaled value), where the BigInt/Long distinction carries no meaning. */
static Clove *int_demote(Clove *v) {
    int64_t i;
    return v->tag == CLOVE_BIGINT && int_value(v, &i) ? mk_int(i) : v;
}

static int64_t as_int(Clove *v, const char *what) {
    if (v != NULL) {
        int64_t i;
        if (int_value(v, &i)) return i;
        /* Clojure coerces at integer positions (RT.intCast): (nth v 1.9) is
         * index 1, (subs s 1/2) index 0 -- truncation toward zero, which is
         * what a C cast already does. Numeric code that computes an index in
         * floating point (chebfun, array shapes) relies on this. A BIGINT
         * that gets past int_value is out of int64 range: the error below. */
        if (v->tag == CLOVE_DOUBLE || v->tag == CLOVE_RATIO || v->tag == CLOVE_BIGDEC) {
            double d = as_num(v);
            if (!(d >= -9.2233720368547758e18 && d < 9.2233720368547758e18))   /* 2^63 does not fit */
                clove_error("%s: value out of integer range: %g", what, d);
            return (int64_t)d;
        }
    }
    /* the JVM's two type errors: nil where a number goes is an NPE, anything
     * else a ClassCastException -- classed so a typed catch sees them */
    clove_error_cls(v == NULL || v == NIL ? "NullPointerException" : "ClassCastException",
                   "%s: expected a number, got %s", what, val_desc(v));
    return 0;
}

/* ───── Growable string buffer ───────────────────────────────────────── */

/* Shared by the reader (string escapes) and the printer, so that `str`,
 * `pr-str`, and stdout printing all use a single implementation. */
typedef struct { char *data; size_t len, cap; } SBuf;
static void bd_print(SBuf *sb, Clove *v);

static void sb_grow(SBuf *sb, size_t need) {
    if (sb->len + need + 1 <= sb->cap) return;
    sb->cap = sb->cap ? sb->cap * 2 : 64;
    while (sb->len + need + 1 > sb->cap) sb->cap *= 2;
    sb->data = realloc(sb->data, sb->cap);
    if (!sb->data) clove_error("out of memory");
}
static void sb_putc(SBuf *sb, char c) { sb_grow(sb, 1); sb->data[sb->len++] = c; sb->data[sb->len] = '\0'; }
static void sb_putn(SBuf *sb, const char *s, size_t n) {
    sb_grow(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n; sb->data[sb->len] = '\0';
}
static void sb_puts(SBuf *sb, const char *s) {
    size_t n = strlen(s);
    sb_grow(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n; sb->data[sb->len] = '\0';
}
static void sb_printf(SBuf *sb, const char *fmt, ...) {
    va_list ap, ap2; va_start(ap, fmt); va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);   /* any length: no fixed buffer to cut it */
    va_end(ap2);
    if (n > 0) {
        sb_grow(sb, (size_t)n + 1);
        vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap);
        sb->len += (size_t)n;
    }
    va_end(ap);
}

/* intern "ns/name" with no length cap (the stack buffer is only the fast path) */
static const char *intern_qual_n(const char *ns, size_t nl, const char *nm, size_t ml) {
    char sbuf[256];
    size_t len = nl + 1 + ml;
    char *buf = len < sizeof sbuf ? sbuf : malloc(len + 1);
    if (!buf) clove_error("out of memory");
    memcpy(buf, ns, nl); buf[nl] = '/';
    memcpy(buf + nl + 1, nm, ml); buf[len] = '\0';
    const char *r = intern(buf, len);
    if (buf != sbuf) free(buf);
    return r;
}
static const char *intern_qual(const char *ns, const char *nm) {
    return intern_qual_n(ns, strlen(ns), nm, strlen(nm));
}

/* ───── Reader ───────────────────────────────────────────────────────── */

/* Reader syntax error with the source line when tracking is on —
 * "unterminated list" with no location sent users paren-hunting. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, format(printf, 1, 2)))
#endif
static void rd_error(const char *fmt, ...) {
    static SBuf mb;   /* reused: clove_error copies it into err_msg */
    mb.len = 0;
    va_list ap, ap2;
    va_start(ap, fmt); va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    sb_grow(&mb, n > 0 ? (size_t)n + 1 : 1);
    vsnprintf(mb.data, n > 0 ? (size_t)n + 1 : 1, fmt, ap);
    va_end(ap);
    const char *msg = mb.data;
    if (rd_line > 0 && rd_file_cell)
        clove_error("%s (%s:%d)", msg, rd_file_cell->as.str, rd_line);
    if (rd_line > 0) clove_error("%s (line %d)", msg, rd_line);
    clove_error("%s", msg);
}

static void skip_ws(const char **p) {
    while (**p) {
        if (**p == '\n') { if (rd_line) { rd_line++; rd_line_start = *p + 1; } (*p)++; }
        else if (isspace((unsigned char)**p) || **p == ',') { (*p)++; }
        else if (**p == ';') { while (**p && **p != '\n') (*p)++; }
        /* #! ... : shebang / dispatch comment. Clojure registers `!` in the
         * dispatch table as a comment reader, so this is a line comment
         * ANYWHERE, not just line 1 -- which is also what makes an executable
         * `#!/usr/bin/env clove` script just work on every load path. The \n
         * is left for the branch above, so rd_line stays accurate. */
        else if (**p == '#' && (*p)[1] == '!') { while (**p && **p != '\n') (*p)++; }
        else break;
    }
}

static bool is_sym_char(int c) {
    if (c == '\0' || isspace(c)) return false;
    return !strchr("()[]{}\";`,~@", c);  /* ' is legal INSIDE symbols (coll') */
}

/* ── tagged literals: #inst, #uuid ──
 * The reader builds the VALUE, as Clojure's default data readers do, so
 * read-string / edn data and source code agree. Values are typed maps:
 * #inst -> {:clove/type :Date :ms <epoch-ms>} (java.util.Date, as on the JVM)
 * #uuid -> {:clove/type :UUID :s "<lowercase canonical string>"} */

/* Days since 1970-01-01 for a proleptic-Gregorian civil date (H. Hinnant). */
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = yoe + era * 400 + (*m <= 2);
}

static bool inst_digits(const char **q, int n, int *out) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (!isdigit((unsigned char)(*q)[i])) return false;
        v = v * 10 + ((*q)[i] - '0');
    }
    *q += n; *out = v;
    return true;
}

/* RFC 3339 as Clojure's #inst reader takes it: yyyy[-MM[-dd[THH[:mm[:ss
 * [.fff…]]]]]][Z|±HH:mm], every part after the year optional. */
static bool parse_inst(const char *s, int64_t *ms_out) {
    const char *q = s;
    int y, mo = 1, d = 1, h = 0, mi = 0, se = 0, oh = 0, om = 0, sign = 0;
    int64_t frac = 0;
    if (!inst_digits(&q, 4, &y)) return false;
    if (*q == '-') { q++; if (!inst_digits(&q, 2, &mo)) return false;
     if (*q == '-') { q++; if (!inst_digits(&q, 2, &d)) return false;
      if (*q == 'T') { q++; if (!inst_digits(&q, 2, &h)) return false;
       if (*q == ':') { q++; if (!inst_digits(&q, 2, &mi)) return false;
        if (*q == ':') { q++; if (!inst_digits(&q, 2, &se)) return false;
         if (*q == '.') {
             q++;
             int nd = 0;
             while (isdigit((unsigned char)*q)) {
                 if (nd < 3) frac = frac * 10 + (*q - '0');
                 nd++; q++;
             }
             if (nd == 0) return false;
             for (; nd < 3; nd++) frac *= 10;
         } } } } } }
    if (*q == 'Z' || *q == 'z') q++;
    else if (*q == '+' || *q == '-') {
        sign = *q == '-' ? -1 : 1; q++;
        if (!inst_digits(&q, 2, &oh)) return false;
        if (*q == ':') q++;
        if (!inst_digits(&q, 2, &om)) return false;
    }
    if (*q) return false;
    static const int mdays[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (mo < 1 || mo > 12 || d < 1 || d > (mo == 2 && !leap ? 28 : mdays[mo - 1]) ||
        h > 23 || mi > 59 || se > (mi == 59 ? 60 : 59) || oh > 23 || om > 59)
        return false;
    int64_t secs = ((days_from_civil(y, mo, d) * 24 + h) * 60 + mi) * 60 + se;
    secs -= (int64_t)sign * (oh * 3600 + om * 60);
    *ms_out = secs * 1000 + frac;
    return true;
}

/* java.util.UUID.fromString's canonical shape: 8-4-4-4-12 hex digits. */
static bool uuid_canon(const char *s, char out[37]) {
    if (strlen(s) != 36) return false;
    for (int i = 0; i < 36; i++) {
        unsigned char c = (unsigned char)s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
        else if (!isxdigit(c)) return false;
        out[i] = (char)tolower(c);
    }
    out[36] = 0;
    return true;
}

static Clove *mk_typed2(const char *type, const char *k, Clove *v) {
    Clove *m = map_assoc(mk_map(), mk_kw(intern("clove/type", 10)),
                         mk_kw(intern(type, strlen(type))));
    return map_assoc(m, mk_kw(intern(k, strlen(k))), v);
}

/* Inside a #? form every branch is read, but Clojure suppresses tag lookup in
 * the branches it skips: #?(:clj x :cljs #js {}) must not fail on #js. While
 * this is nonzero an unknown (or malformed) tag reads as a quoted
 * tagged-literal value instead of raising. Reset at each top-level read. */
static int rd_suppress_tags;
static void sb_put_utf8(SBuf *sb, int32_t cp);

static Clove *read_tagged(Clove *tag, Clove *form) {
    const char *t = tag->as.sym;
    bool is_str = form != NULL && form != NIL && form->tag == CLOVE_STRING;
    if (strcmp(t, "inst") == 0 && is_str) {
        int64_t ms;
        if (parse_inst(form->as.str, &ms)) return mk_typed2("Date", "ms", mk_int(ms));
        if (!rd_suppress_tags) rd_error("Unrecognized date/time syntax: %s", form->as.str);
    } else if (strcmp(t, "uuid") == 0 && is_str) {
        char buf[37];
        if (uuid_canon(form->as.str, buf)) return mk_typed2("UUID", "s", mk_str(buf, 36));
        if (!rd_suppress_tags) rd_error("Invalid UUID string: %s", form->as.str);
    } else if (!rd_suppress_tags) {
        if (strcmp(t, "inst") == 0 || strcmp(t, "uuid") == 0)
            rd_error("#%s expects a string", t);
        rd_error("No reader function for tag %s", t);
    }
    Clove *tl = map_assoc(mk_typed2("TaggedLiteral", "tag", tag),
                          mk_kw(intern("form", 4)), form);
    return mk_cons(mk_sym(intern("quote", 5)), mk_cons(tl, NIL));
}

/* Digits in a radix as a magnitude (INT, or BIGINT past int64); NULL when
 * a character is not a digit of that radix or there are none. */
static Clove *radix_digits(const char *s, size_t len, int radix) {
    if (len == 0) return NULL;
    uint64_t u = 0; Clove *acc = NULL;
    for (size_t i = 0; i < len; i++) {
        int c = (unsigned char)s[i];
        int dv = c >= '0' && c <= '9' ? c - '0' : isalpha(c) ? tolower(c) - 'a' + 10 : 99;
        if (dv >= radix) return NULL;
        if (!acc && u <= ((uint64_t)INT64_MAX - (uint64_t)dv) / (uint64_t)radix) { u = u * (uint64_t)radix + (uint64_t)dv; continue; }
        if (!acc) acc = mk_int((int64_t)u);
        acc = big_addsub(big_mul(acc, mk_int(radix)), mk_int(dv), 0);
    }
    return acc ? acc : mk_int((int64_t)u);
}

/* A number token, by Clojure's LispReader patterns: the whole token must
 * match or it is an error ([12abc 3] is not [12 3]). Integers: decimal
 * (leading zeros stay decimal, a clove choice: 017 is 17), 0x hex, NNrDDD
 * radix, optional N; hex and radix past a Long become BigInts. Ratios
 * d/d, floats d(.d*)?(e[+-]?d)?, and a trailing M for BigDecimal. */
static Clove *read_number(const char *start, size_t n) {
    const char *q = start, *e = start + n;
    bool neg = false;
    if (*q == '+' || *q == '-') neg = *q++ == '-';
    size_t m = (size_t)(e - q);
#define BADNUM() rd_error("Invalid number: %.*s", (int)(n > 80 ? 80 : n), start)
    size_t dn = 0; while (dn < m && isdigit((unsigned char)q[dn])) dn++;
    Clove *mag = NULL; bool hasN = false;
    if (dn == m || (dn + 1 == m && q[dn] == 'N')) {            /* decimal integer */
        hasN = dn < m;
        if (!hasN && dn < 19) {
            int64_t v = 0; for (size_t i = 0; i < dn; i++) v = v * 10 + (q[i] - '0');
            return mk_int(neg ? -v : v);
        }
        mag = big_from_decimal(q);                               /* stops at N */
    } else if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {   /* hex */
        hasN = e[-1] == 'N';
        mag = radix_digits(q + 2, m - 2 - hasN, 16);
    } else if (dn >= 1 && dn <= 2 && q[0] != '0' && (q[dn] == 'r' || q[dn] == 'R')) {
        int radix = atoi(q);
        if (radix < 2 || radix > 36) rd_error("Radix out of range: %.*s", (int)(n > 80 ? 80 : n), start);
        mag = radix_digits(q + dn + 1, m - dn - 1, radix);
    } else if (dn > 0 && q[dn] == '/') {                        /* ratio */
        const char *d = q + dn + 1;
        if (d == e) BADNUM();
        for (const char *t = d; t < e; t++) if (!isdigit((unsigned char)*t)) BADNUM();
        Clove *num = big_from_decimal(q);                        /* stops at / */
        return make_ratio(neg ? big_addsub(mk_int(0), num, 1) : num, big_from_decimal(d));
    } else if (e[-1] == 'M') {
        Clove *d = bd_parse(start, n - 1);
        if (!d || !isdigit((unsigned char)q[0])) BADNUM();
        return d;
    } else {                                                     /* float */
        size_t i = dn;
        if (i < m && q[i] == '.') { i++; while (i < m && isdigit((unsigned char)q[i])) i++; }
        if (i < m && (q[i] == 'e' || q[i] == 'E')) {
            i++;
            if (i < m && (q[i] == '+' || q[i] == '-')) i++;
            size_t j = i; while (i < m && isdigit((unsigned char)q[i])) i++;
            if (i == j) BADNUM();
        }
        if (i != m) BADNUM();
        char sbuf[64];
        char *buf = n < sizeof sbuf ? sbuf : xmalloc(n + 1);
        memcpy(buf, start, n); buf[n] = '\0';
        double dv = strtod(buf, NULL);
        if (buf != sbuf) free(buf);
        return mk_double(dv);
    }
    if (!mag) BADNUM();
#undef BADNUM
    if (neg) mag = big_addsub(mk_int(0), mag, 1);
    return hasN ? to_bigint(mag) : mag;
}

static Clove *read_atom(const char **p) {
    const char *start = *p;
    while (is_sym_char((unsigned char)**p)) (*p)++;
    size_t n = *p - start;
    if (n == 0) rd_error("unexpected character: %c", **p);

    /* Number? Accept [+-]?(digits)(.digits)? */
    bool is_num = (isdigit((unsigned char)start[0]) ||
                   ((start[0] == '+' || start[0] == '-') && n > 1 &&
                    isdigit((unsigned char)start[1])));
    if (is_num) return read_number(start, n);

    /* Keyword? */
    if (start[0] == ':') {
        if (n == 1) rd_error("invalid token: :");
        if (start[1] == ':') {
            /* ::name -> :current-ns/name ; ::alias/name -> :full-ns/name */
            if (n == 2) rd_error("invalid token: ::");
            const char *body = start + 2;
            size_t blen = n - 2;
            const char *slash = memchr(body, '/', blen);
            if (slash) {
                size_t alen = (size_t)(slash - body);
                const char *al = intern(body, alen);
                const char *full = alias_lookup(al, cur_reader_ns);
                if (!full) full = cur_reader_ns;
                if (!full) full = "";
                return mk_kw(intern_qual_n(full, strlen(full), slash + 1, blen - alen - 1));
            }
            const char *home = cur_reader_ns ? cur_reader_ns : "";
            return mk_kw(intern_qual_n(home, strlen(home), body, blen));
        }
        return mk_kw(intern(start + 1, n - 1));
    }

    /* Literals */
    if (n == 3 && memcmp(start, "nil", 3) == 0) return NIL;
    if (n == 4 && memcmp(start, "true", 4) == 0) return TRUE;
    if (n == 5 && memcmp(start, "false", 5) == 0) return FALSE;

    return mk_sym(intern(start, n));
}

/* Four hex digits after a \u, as a codepoint. */
static int32_t rd_hex4(const char *s) {
    int32_t cp = 0;
    for (int k = 0; k < 4; k++) {
        char h = s[k];
        int d = (h >= '0' && h <= '9') ? h - '0'
              : (h >= 'a' && h <= 'f') ? h - 'a' + 10
              : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
        if (d < 0) rd_error("Invalid unicode escape: \\u%.*s", k + (h != '\0'), s);
        cp = cp * 16 + d;
    }
    return cp;
}

static Clove *read_string(const char **p) {
    (*p)++; /* consume opening " */
    SBuf sb = {0};
    while (**p && **p != '"') {
        char c = **p;
        if (c == '\\') {
            (*p)++;
            switch (**p) {
                case 'n':  sb_putc(&sb, '\n'); break;
                case 't':  sb_putc(&sb, '\t'); break;
                case 'r':  sb_putc(&sb, '\r'); break;
                case 'b':  sb_putc(&sb, '\b'); break;
                case 'f':  sb_putc(&sb, '\f'); break;
                case '\\': sb_putc(&sb, '\\'); break;
                case '"':  sb_putc(&sb, '"');  break;
                case 'u': {  /* \uXXXX, exactly four hex digits; a surrogate pair is one char */
                    int32_t cp = rd_hex4(*p + 1);
                    *p += 4;  /* outer (*p)++ eats the last digit */
                    if (cp >= 0xD800 && cp <= 0xDBFF && (*p)[1] == '\\' && (*p)[2] == 'u') {
                        int32_t lo = rd_hex4(*p + 3);
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            *p += 6;
                        }
                    }
                    sb_put_utf8(&sb, cp);
                    break;
                }
                case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
                    int32_t cp = 0; int k = 0;   /* octal \0 .. \377, up to three digits */
                    for (; k < 3; k++) {   /* Clojure stops at whitespace or a macro char */
                        char o = (*p)[k];
                        if (!o || isspace((unsigned char)o) || strchr("\";'@^`~()[]{}\\%#", o)) break;
                        if (o < '0' || o > '7') rd_error("Invalid digit %c in unicode character.", o);
                        cp = cp * 8 + (o - '0');
                    }
                    if (cp > 0377) rd_error("Octal escape sequence must be in range [0, 377].");
                    sb_put_utf8(&sb, cp);
                    *p += k - 1;
                    break;
                }
                case '\0': rd_error("unterminated string");
                default:   rd_error("unsupported escape: \\%c", **p);
            }
        } else {
            if (c == '\n' && rd_line) { rd_line++; rd_line_start = *p + 1; }
            sb_putc(&sb, c);
        }
        (*p)++;
    }
    if (**p != '"') rd_error("unterminated string");
    (*p)++; /* consume closing " */
    Clove *r = mk_str(sb.data ? sb.data : "", sb.len);
    free(sb.data);
    return r;
}

static Clove *read_list(const char **p, char close) {
    int col0 = (rd_line && rd_line_start && *p >= rd_line_start)
        ? (int)(*p - rd_line_start) + 1 : 0;
    (*p)++; /* consume open */
    int line0 = rd_line;
    Clove *head = NIL, **tail = &head;
    for (;;) {
        skip_ws(p);
        if (**p == '\0') rd_error("unterminated list");
        if (**p == close) {
            (*p)++;
            if (line0 && head != NIL) {   /* location for error traces */
                Clove *m = mk_map();
                m = map_assoc(m, mk_kw(intern("line", 4)), mk_int(line0));
                if (col0) m = map_assoc(m, mk_kw(intern("col", 3)), mk_int(col0));
                if (rd_file_cell)
                    m = map_assoc(m, mk_kw(intern("file", 4)), rd_file_cell);
                head->meta = m;
            }
            return head;
        }
        Clove *item = read_form(p);
        /* unpack #?@ splice markers into this list */
        if (item != NULL && item != NIL && item->tag == CLOVE_LIST &&
            item->as.cons.head->tag == CLOVE_SYMBOL &&
            item->as.cons.head->as.sym == intern("**reader-splice**", 17)) {
            Clove *branch = item->as.cons.tail->as.cons.head;
            for (Clove *s = to_seq(branch); s && s->tag == CLOVE_LIST; s = s->as.cons.tail) {
                *tail = mk_cons(s->as.cons.head, NIL);
                tail = &(*tail)->as.cons.tail;
            }
            continue;
        }
        *tail = mk_cons(item, NIL);
        tail = &(*tail)->as.cons.tail;
    }
}

/* Find the %-params a #() body uses: an iterative worklist over nested
 * collections. Its own frame, so read_form's recursion stays small. */
static __attribute__((noinline)) void fnlit_scan(Clove *body, int *maxnp, bool *pctp, bool *variadicp) {
    int maxn = 0;
    bool pct = false, variadic = false;
    /* everything pushed is reachable from body, so the heap worklist needs no rooting */
    size_t cap = 64, wn = 0;
    Clove **work = xmalloc(cap * sizeof *work);
#define FNLIT_PUSH(x) do { if (wn == cap) work = xrealloc(work, (cap *= 2) * sizeof *work); work[wn++] = (x); } while (0)
    FNLIT_PUSH(body);
    while (wn > 0) {
        Clove *f = work[--wn];
        if (!f || f == NIL) continue;
        if (f->tag == CLOVE_SYMBOL && f->as.sym[0] == '%') {
            const char *s = f->as.sym;
            if (s[1] == '\0') { pct = true; if (maxn < 1) maxn = 1; }
            else if (s[1] == '&' && s[2] == '\0') variadic = true;
            else if (s[1] >= '1' && s[1] <= '9' && s[2] == '\0') {
                if (s[1] - '0' > maxn) maxn = s[1] - '0';
            }
        } else if (f->tag == CLOVE_LIST) {
            for (Clove *l = f; l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
                FNLIT_PUSH(l->as.cons.head);
        } else if (f->tag == CLOVE_VECTOR) {
            for (size_t i = 0; i < vec_len(f); i++)
                FNLIT_PUSH(vec_nth(f, i));
        } else if (f->tag == CLOVE_MAP) {
            for (Clove *e = map_entry_list(f); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                FNLIT_PUSH(e->as.cons.head->as.cons.head);
                FNLIT_PUSH(e->as.cons.head->as.cons.tail);
            }
        } else if (f->tag == CLOVE_SET) {
            for (Clove *e = set_element_list(f); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
                FNLIT_PUSH(e->as.cons.head);
        }
    }
#undef FNLIT_PUSH
    free(work);
    *maxnp = maxn; *pctp = pct; *variadicp = variadic;
}

static Clove *read_form(const char **p) {
    clove_check_stack();
    skip_ws(p);
    char c = **p;
    if (c == '\0') return NULL;
    if (c == '(') { Clove *l = read_list(p, ')'); return l == NIL ? EMPTY : l; }
    if (c == '[') {
        /* v0: treat [ … ] as a list tagged for vector semantics later. For
         * now use the list reader and rewrap. Persistent vectors arrive
         * with the PVec milestone. */
        Clove *list = read_list(p, ']');
        Clove *v = mk_empty_vec();
        for (Clove *l = list; l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
            v = vec_conj1(v, l->as.cons.head);
        return v;
    }
    if (c == '#' && (*p)[1] == '^') { (*p)++; c = '^'; }  /* #^ = archaic ^ metadata */
    if (c == '^') {
        /* ^m form attaches m to the form itself, as Clojure's reader does:
         * ^:kw is {:kw true}, ^Sym and ^"str" are {:tag ..}, ^[..] is
         * {:param-tags [..]}. The entries stay unevaluated; eval evaluates
         * them where Clojure does (collection literals, fn, def). An outer
         * ^ wins a key over an inner one. */
        (*p)++;
        Clove *m = read_form(p);
        Clove *form = m ? read_form(p) : NULL;
        if (!m || !form) clove_error("unexpected EOF after ^ metadata");
        CloveTag mt = m == NIL ? CLOVE_NIL : m->tag;
        if (mt == CLOVE_KEYWORD) m = map_assoc(mk_map(), m, TRUE);
        else if (mt == CLOVE_SYMBOL || mt == CLOVE_STRING)
            m = map_assoc(mk_map(), mk_kw(intern("tag", 3)), m);
        else if (mt == CLOVE_VECTOR)
            m = map_assoc(mk_map(), mk_kw(intern("param-tags", 10)), m);
        else if (mt != CLOVE_MAP)
            rd_error("Metadata must be Symbol,Keyword,String or Map");
        CloveTag ft = form == NIL ? CLOVE_NIL : form->tag;
        if (ft == CLOVE_EMPTY) form = alloc(CLOVE_EMPTY);   /* () is a shared singleton */
        else if (ft != CLOVE_SYMBOL && ft != CLOVE_LIST && ft != CLOVE_VECTOR &&
                 ft != CLOVE_MAP && ft != CLOVE_SET)
            rd_error("Metadata can only be applied to IMetas");
        if (form->meta && form->meta->tag == CLOVE_MAP) {
            Clove *merged = form->meta;
            for (Clove *e = map_entry_list(m); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
                merged = map_assoc(merged, e->as.cons.head->as.cons.head,
                                   e->as.cons.head->as.cons.tail);
            m = merged;
        }
        if (ft == CLOVE_VECTOR) return vec_with_meta(form, m);  /* [] is a singleton */
        form->meta = m;
        return form;
    }
    if (c == '\\') {  /* char literal => CLOVE_CHAR */
        (*p)++;
        const char *start = *p;
        while (is_sym_char((unsigned char)**p)) (*p)++;
        size_t n = (size_t)(*p - start);
        if (n == 0) { (*p)++; return mk_char((unsigned char)*(*p - 1)); }  /* \( etc */
        if (n == 1) return mk_char((unsigned char)start[0]);
        if (n == 5 && !memcmp(start, "space", 5)) return mk_char(' ');
        if (n == 7 && !memcmp(start, "newline", 7)) return mk_char('\n');
        if (n == 3 && !memcmp(start, "tab", 3)) return mk_char('\t');
        if (n == 6 && !memcmp(start, "return", 6)) return mk_char('\r');
        if (n == 8 && !memcmp(start, "formfeed", 8)) return mk_char('\f');
        if (n == 9 && !memcmp(start, "backspace", 9)) return mk_char('\b');
        if (start[0] == 'u' && n == 5) {             /* \uXXXX hex codepoint */
            int32_t cp = rd_hex4(start + 1);
            if (cp >= 0xD800 && cp <= 0xDFFF) rd_error("Invalid character constant: \\u%.4s", start + 1);
            return mk_char(cp);
        }
        if (start[0] == 'o' && n >= 2 && n <= 4) {   /* \oNNN octal, at most \o377 */
            int32_t cp = 0;
            for (size_t i = 1; i < n; i++) {
                if (start[i] < '0' || start[i] > '7') rd_error("Invalid digit: %c", start[i]);
                cp = cp * 8 + (start[i] - '0');
            }
            if (cp > 0377) rd_error("Octal escape sequence must be in range [0, 377].");
            return mk_char(cp);
        }
        if ((unsigned char)start[0] >= 0x80) {   /* a literal multi-byte UTF-8 char, e.g. \⁹ */
            const unsigned char *s = (const unsigned char *)start;
            int32_t cp = 0; size_t len = 0;
            if ((s[0] & 0xE0) == 0xC0) { cp = s[0] & 0x1F; len = 2; }
            else if ((s[0] & 0xF0) == 0xE0) { cp = s[0] & 0x0F; len = 3; }
            else if ((s[0] & 0xF8) == 0xF0) { cp = s[0] & 0x07; len = 4; }
            if (len && len == n) {
                for (size_t i = 1; i < len; i++) cp = (cp << 6) | (s[i] & 0x3F);
                return mk_char(cp);
            }
        }
        rd_error("Unsupported character: \\%.*s", (int)(n > 40 ? 40 : n), start);
    }
    if (c == '#' && (*p)[1] == '_') {
        *p += 2;
        read_form(p);   /* read and discard the next form */
        skip_ws(p);
        /* return the FOLLOWING real form (so stacked #_ #_ discard two, and a
         * #_ at a call/collection position yields the next element). At a
         * closing delimiter or EOF there is none → splice zero elements. */
        char d = **p;
        if (d == '\0') return NULL;   /* nothing follows: as at EOF */
        if (d == ')' || d == ']' || d == '}')
            return mk_cons(mk_sym(intern("**reader-splice**", 17)),
                           mk_cons(NIL, NIL));
        return read_form(p);
    }
    if (c == '#' && (*p)[1] == '\'') {  /* #'x => (var x) */
        *p += 2;
        Clove *form = read_form(p);
        return mk_cons(mk_sym(intern("var", 3)), mk_cons(form, NIL));
    }
    if (c == '#' && (*p)[1] == 'p' &&
        (isspace((unsigned char)(*p)[2]) || (*p)[2] == '(' || (*p)[2] == '[' ||
         (*p)[2] == '{' || (*p)[2] == '"')) {
        /* #p expr — debug-print shorthand: reads as (dbg expr). The guard
         * (whitespace or opening delimiter after the p) keeps genuine tagged
         * literals like #path{...} out of this branch. */
        int line0 = rd_line;
        *p += 2;
        skip_ws(p);
        Clove *form = read_form(p);
        Clove *w = mk_cons(mk_sym(intern("dbg", 3)), mk_cons(form, NIL));
        if (form != NULL && form != NIL && form->tag == CLOVE_LIST && form->meta)
            w->meta = form->meta;              /* dbg reports the inner form's location */
        else if (line0) {
            Clove *m = map_assoc(mk_map(), mk_kw(intern("line", 4)), mk_int(line0));
            if (rd_file_cell) m = map_assoc(m, mk_kw(intern("file", 4)), rd_file_cell);
            w->meta = m;
        }
        return w;
    }
    if (c == '#' && (*p)[1] == '#') {  /* ##Inf ##-Inf ##NaN */
        *p += 2;
        if (!strncmp(*p, "Inf", 3))  { *p += 3; return mk_double(INFINITY); }
        if (!strncmp(*p, "-Inf", 4)) { *p += 4; return mk_double(-INFINITY); }
        if (!strncmp(*p, "NaN", 3))  { *p += 3; return mk_double(NAN); }
        clove_error("unknown ## literal (expected ##Inf, ##-Inf, ##NaN)");
    }
    if (c == '#' && (*p)[1] == '?') {
        /* reader conditional: pick a branch by PRIORITY :clove (or the old
         * :cljc, the project's former name) > :bb >
         * :default > :clj. :clove always wins (clove-specific); :bb next — a
         * library's babashka branch is its JVM-class-free path (specter's
         * MutableCell is a defrecord under :bb, an imported Java class under
         * :clj), which is what clove can run; :default beats :clj so a
         * portable #?(:clj java :default portable) still takes the portable
         * branch; :clj is a last resort so clove can still load clj-only
         * conditionals like #?(:clj X :cljs Y) (taking X). #?@(...) splices the
         * branch into the enclosing list — a marker cons read_list unpacks. */
        *p += 2;
        bool splicing = **p == '@';
        if (splicing) (*p)++;
        skip_ws(p);
        if (**p != '(') clove_error("#? expects a list");
        rd_suppress_tags++;
        Clove *clauses = read_list(p, ')');
        rd_suppress_tags--;
        static const char *KW_CLOVE, *KW_CLJC_OLD, *KW_CLJ, *KW_DEFAULT, *KW_BB;
        if (!KW_CLOVE) { KW_CLOVE = intern("clove", 5); KW_CLJ = intern("clj", 3);
                        KW_CLJC_OLD = intern("cljc", 4);   /* the pre-rename feature name */
                        KW_DEFAULT = intern("default", 7); KW_BB = intern("bb", 2); }
        Clove *b_clove = NULL, *b_clj = NULL, *b_default = NULL, *b_bb = NULL;
        for (Clove *l = clauses; l && l->tag == CLOVE_LIST && l->as.cons.tail != NIL;
             l = l->as.cons.tail->as.cons.tail) {
            Clove *k = l->as.cons.head;
            Clove *branch = l->as.cons.tail->as.cons.head;
            if (k->tag == CLOVE_KEYWORD) {
                if ((k->as.kw == KW_CLOVE || k->as.kw == KW_CLJC_OLD) && !b_clove) b_clove = branch;
                else if (k->as.kw == KW_BB && !b_bb) b_bb = branch;
                else if (k->as.kw == KW_CLJ && !b_clj) b_clj = branch;
                else if (k->as.kw == KW_DEFAULT && !b_default) b_default = branch;
            }
            if (l->as.cons.tail == NIL) break;
        }
        {
            Clove *branch = b_clove ? b_clove : b_bb ? b_bb : b_default ? b_default : b_clj;
            if (branch) {
                if (!splicing) return branch;
                return mk_cons(mk_sym(intern("**reader-splice**", 17)),
                               mk_cons(branch, NIL));
            }
        }
        /* no matching branch: vanish entirely (read_list — which also backs
         * vector reading — unpacks the marker), matching Clojure where the form
         * is elided, NOT read as nil. A spurious nil here would otherwise land
         * as a fn param / call arg / :keys entry and skew arities. */
        return mk_cons(mk_sym(intern("**reader-splice**", 17)),
                       mk_cons(NIL, NIL));
    }
    if (c == '#' && (*p)[1] == '(') {
        /* #(...) => (fn [%1 ...] (...)); % aliases %1, %& is the rest arg */
        (*p)++;
        Clove *body = read_form(p);
        int maxn = 0;
        bool pct = false, variadic = false;
        fnlit_scan(body, &maxn, &pct, &variadic);
        Clove *items[11];
        size_t ni = 0;
        /* params are always %1..%maxn; bare % is an alias for %1 (Clojure), so a
         * body mixing % and %1 is fine — we bind % via a let below. */
        for (int i = 1; i <= maxn; i++) {
            char nm[4] = {'%', (char)('0' + i), 0, 0};
            items[ni++] = mk_sym(intern(nm, 2));
        }
        if (variadic) {
            items[ni++] = mk_sym(intern("&", 1));
            items[ni++] = mk_sym(intern("%&", 2));
        }
        Clove *params = mk_vector(items, ni);
        if (pct) {   /* (let [% %1] body) so bare % refers to the first param */
            Clove *bv2[2] = { mk_sym(intern("%", 1)), mk_sym(intern("%1", 2)) };
            body = mk_cons(mk_sym(intern("let", 3)),
                           mk_cons(mk_vector(bv2, 2), mk_cons(body, NIL)));
        }
        return mk_cons(mk_sym(intern("fn", 2)),
                       mk_cons(params, mk_cons(body, NIL)));
    }
    if (c == '#' && (*p)[1] == '"') {
        /* Raw string for regex patterns, Clojure rule: a backslash and its
         * following char pass through as a PAIR — so #"\\\\" is two literal
         * backslashes and the trailing \\ of a pattern can never eat the
         * closing quote (markdown-clj's escape table hit exactly that). \"
         * stays in the pattern; the engine treats it as a literal quote. */
        *p += 2;
        SBuf sb = {0};
        while (**p && **p != '"') {
            if (**p == '\\' && (*p)[1]) {
                sb_putc(&sb, **p);
                sb_putc(&sb, (*p)[1]);
                *p += 2;
                continue;
            }
            sb_putc(&sb, **p);
            (*p)++;
        }
        if (**p != '"') clove_error("unterminated regex literal");
        (*p)++;
        Clove *r = mk_str(sb.data ? sb.data : "", sb.len);
        free(sb.data);
        /* Tag as a regex: str/split etc. dispatch on this meta. The map is
         * rebuilt per literal (cheap; a static would dodge the GC roots). */
        r->meta = map_assoc(mk_map(), mk_kw(intern("regex", 5)), TRUE);
        return r;
    }
    if (c == '#' && (*p)[1] == ':') {
        /* namespaced map: #:ns{...} => {:ns/k v}; #::{...} uses the current ns.
         * A key that's already qualified is kept; :_/k means "no namespace". */
        *p += 2;
        bool auto_ns = (**p == ':');
        if (auto_ns) (*p)++;
        const char *ns0 = *p;
        while (**p && **p != '{' && !isspace((unsigned char)**p)) (*p)++;
        size_t nl = (size_t)(*p - ns0);
        const char *nsbuf = nl ? intern(ns0, nl) : NULL;
        skip_ws(p);
        if (**p != '{') clove_error("namespaced map literal expects {");
        const char *ns = nl ? nsbuf : (cur_reader_ns ? cur_reader_ns : "user");
        Clove *list = read_list(p, '}');
        if (list_len(list) % 2 != 0) rd_error("map literal must contain an even number of forms");
        Clove *m = mk_map();
        for (Clove *l = list; l && l->tag == CLOVE_LIST; l = l->as.cons.tail->as.cons.tail) {
            Clove *k = l->as.cons.head, *val = l->as.cons.tail->as.cons.head;
            const char *nm = k->tag == CLOVE_KEYWORD ? k->as.kw : k->tag == CLOVE_SYMBOL ? k->as.sym : NULL;
            if (nm) {
                const char *slash = strchr(nm, '/');
                if (slash) {                       /* already qualified (or _/k) */
                    if (nm[0] == '_' && nm[1] == '/') {
                        const char *bare = nm + 2;
                        k = k->tag == CLOVE_KEYWORD ? mk_kw(intern(bare, strlen(bare)))
                                                   : mk_sym(intern(bare, strlen(bare)));
                    }
                } else {
                    const char *q = intern_qual(ns, nm);
                    k = k->tag == CLOVE_KEYWORD ? mk_kw(q) : mk_sym(q);
                }
            }
            m = map_assoc(m, k, val);
        }
        return m;
    }
    if (c == '#' && (*p)[1] == '{') {
        (*p)++;  /* consume '#'; read_list consumes '{' */
        Clove *list = read_list(p, '}');
        /* Elements are unevaluated forms; eval builds the live set.
         * Duplicate literal elements are a reader error, as in Clojure. */
        Clove *s = mk_set();
        for (Clove *l = list; l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
            if (set_contains(s, l->as.cons.head, NULL))
                rd_error("duplicate element in set literal");
            s = set_conj(s, l->as.cons.head);
        }
        return s;
    }
    if (c == '{') {
        Clove *list = read_list(p, '}');
        if (list_len(list) % 2 != 0)
            rd_error("map literal must contain an even number of forms");
        /* Keys here are unevaluated FORMS — eval() builds the live map.
         * Duplicate literal keys are a reader error, as in Clojure. */
        Clove *m = mk_map();
        for (Clove *l = list; l && l->tag == CLOVE_LIST; l = l->as.cons.tail->as.cons.tail) {
            if (map_find(m, l->as.cons.head, NULL))
                rd_error("duplicate key in map literal");
            m = map_assoc(m, l->as.cons.head, l->as.cons.tail->as.cons.head);
        }
        m->as.map.lit_order = list;   /* source order for eval; costs nothing --
                                       * this list is already built and would
                                       * otherwise be garbage */
        return m;
    }
    if (c == '"') return read_string(p);
    if (c == '\'') {
        (*p)++;
        Clove *quoted = read_form(p);
        return mk_cons(mk_sym(intern("quote", 5)), mk_cons(quoted, NIL));
    }
    if (c == '`') {
        (*p)++;
        Clove *form = read_form(p);
        return mk_cons(mk_sym(intern("quasiquote", 10)), mk_cons(form, NIL));
    }
    if (c == '~') {
        (*p)++;
        /* qualified like Clojure (and like @ -> clojure.core/deref above), so
         * code that inspects the form (e.g. Emmy's unquote?) sees the same head */
        const char *tag = "clojure.core/unquote";
        size_t taglen = 20;
        if (**p == '@') { (*p)++; tag = "clojure.core/unquote-splicing"; taglen = 29; }
        Clove *form = read_form(p);
        return mk_cons(mk_sym(intern(tag, taglen)), mk_cons(form, NIL));
    }
    if (c == '#' && isalpha((unsigned char)(*p)[1])) {   /* #tag form */
        (*p)++;
        Clove *tag = read_atom(p);
        if (tag == NULL || tag == NIL || tag->tag != CLOVE_SYMBOL)
            rd_error("reader tag must be a symbol");
        Clove *form = read_form(p);
        return read_tagged(tag, form);
    }
    if (c == '@') {
        (*p)++;
        Clove *form = read_form(p);
        /* @x is clojure.core/deref (qualified, like Clojure) so a namespace that
         * shadows `deref` with its own (e.g. malli's ref deref) doesn't capture it */
        return mk_cons(mk_sym(intern("clojure.core/deref", 18)), mk_cons(form, NIL));
    }
    return read_atom(p);
}

/* ───── Evaluator ────────────────────────────────────────────────────── */

/* Evaluate each form in sequence, return the last result (nil if empty).
 * The shape of fn bodies, do, let, when, and loop. */
/* Between forms, the stack below holds whatever the last one left: frames
 * of the next form that skip a slot would show it to the conservative scan
 * for as long as they run, so the part the last form dirtied is cleared. */
static Clove *eval_body(CloveEnv *env, Clove *body) {
    Clove *r = NIL;
    for (Clove *first = body; body && body->tag == CLOVE_LIST; body = body->as.cons.tail) {
        if (body != first) STACK_SCRUB_HERE();
        r = eval(env, body->as.cons.head);
    }
    return r;
}

static const char *sym_amp(void) {
    static const char *amp;          /* interning is a hash lookup — this
                                      * ran per param per call in dispatch */
    if (!amp) amp = intern("&", 1);
    return amp;
}

/* Recursive destructuring: bind `pattern` to `value` in `scope`.
 *   symbol            → plain binding
 *   [a b & r :as v]   → sequential destructuring (nil-fills past the end)
 *   {a :k}            → bind a to (get value :k)
 *   {:keys [a b] :or {a 1} :as m}
 * :or defaults are forms, evaluated in `scope` when the key is missing. */
static Clove *kvseq_to_map(Clove *s);
/* "a/b" -> "b"; a name without a namespace is returned as is */
static const char *bare_name(const char *nm) {
    const char *sl = strrchr(nm, '/');
    return (sl && sl != nm && sl[1]) ? sl + 1 : nm;
}

static void destructure(CloveEnv *scope, Clove *pattern, Clove *value) {
    if (pattern != NIL && pattern->tag == CLOVE_SYMBOL) {
        env_define(scope, pattern->as.sym, value);
        return;
    }
    if (pattern != NIL && pattern->tag == CLOVE_VECTOR) {
        static const char *KW_AS;
        if (!KW_AS) KW_AS = intern("as", 2);
        /* seq1 cursor, NOT to_seq: [[x & xs]] on an infinite lazy seq must
         * realize one element per binding — to_seq realized the whole seq
         * (a self-recursive sieve def ran away to 17GB). */
        Clove *s = value == NIL ? NIL : seq1(value);
        for (size_t i = 0; i < vec_len(pattern); i++) {
            Clove *pe = vec_nth(pattern, i);
            if (pe->tag == CLOVE_SYMBOL && pe->as.sym == sym_amp()) {
                if (i + 1 >= vec_len(pattern))
                    clove_error("destructure: & needs a binding form");
                Clove *restpat = vec_nth(pattern, ++i);
                destructure(scope, restpat,
                            (restpat != NIL && restpat->tag == CLOVE_MAP)
                            ? kvseq_to_map(s) : s);
                continue;
            }
            if (pe->tag == CLOVE_KEYWORD && pe->as.kw == KW_AS) {
                if (i + 1 >= vec_len(pattern))
                    clove_error("destructure: :as needs a symbol");
                env_define(scope, sym_name(vec_nth(pattern, ++i), ":as"), value);
                continue;
            }
            destructure(scope, pe, s == NIL ? NIL : s->as.cons.head);
            if (s != NIL) s = seq1(s->as.cons.tail);
        }
        return;
    }
    if (pattern != NIL && pattern->tag == CLOVE_MAP) {
        static const char *KW_KEYS, *KW_AS, *KW_OR, *KW_STRS, *KW_SYMS;
        if (!KW_KEYS) {
            KW_KEYS = intern("keys", 4);
            KW_AS = intern("as", 2);
            KW_OR = intern("or", 2);
            KW_STRS = intern("strs", 4);
            KW_SYMS = intern("syms", 4);
        }
        Clove *defaults = NULL;  /* the :or map, if present */
        Clove *pentries = map_entry_list(pattern);
        for (Clove *e = pentries; e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            Clove *k = e->as.cons.head->as.cons.head;
            if (k->tag == CLOVE_KEYWORD && k->as.kw == KW_OR) defaults = e->as.cons.head->as.cons.tail;
        }
        for (Clove *e = pentries; e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            Clove *k = e->as.cons.head->as.cons.head;
            Clove *spec = e->as.cons.head->as.cons.tail;
            if (k->tag == CLOVE_KEYWORD) {
                if (k->as.kw == KW_OR) continue;
                if (k->as.kw == KW_AS) {
                    env_define(scope, sym_name(spec, ":as"), value);
                    continue;
                }
                /* {:a/keys [b]} / {::keys [b]} / {:a/syms [b]}: bare names
                 * look up keys (or symbols) in namespace a */
                const char *dir = k->as.kw, *kns = NULL;
                size_t knl = 0;
                {
                    const char *ks = strrchr(dir, '/');
                    if (ks && ks != dir && ks[1]) {
                        kns = dir; knl = (size_t)(ks - dir);
                        dir = intern(ks + 1, strlen(ks + 1));
                        if (dir != KW_KEYS && dir != KW_SYMS)
                            clove_error("destructure: unsupported map directive :%s", k->as.kw);
                    }
                }
                if (dir == KW_KEYS) {
                    if (spec == NIL || spec->tag != CLOVE_VECTOR)
                        clove_error("destructure: :keys needs a vector of symbols");
                    for (size_t j = 0; j < vec_len(spec); j++) {
                        /* {:keys [a b]} or the keyword shorthand {:keys [:a :b]} */
                        Clove *elt = vec_nth(spec, j);
                        if (elt == NIL) continue;   /* a #?(:cljs ..)-only key elides to nil */
                        const char *nm = elt->tag == CLOVE_KEYWORD
                                         ? elt->as.kw : sym_name(elt, ":keys");
                        if (kns) nm = intern_qual_n(kns, knl, bare_name(nm), strlen(bare_name(nm)));
                        Clove *kw = mk_kw(nm);   /* lookup key keeps the namespace */
                        /* a namespaced key ({:keys [a/b]} / {:keys [::foo]}) binds
                         * the BARE local name (b / foo) to the namespaced value. */
                        const char *slash = strrchr(nm, '/');
                        const char *local = (slash && slash[1])
                                            ? intern(slash + 1, strlen(slash + 1)) : nm;
                        Clove *v = NIL;
                        bool found = value != NIL && value->tag == CLOVE_MAP &&
                                     map_find(value, kw, &v);
                        if (!found && defaults && defaults->tag == CLOVE_MAP) {
                            Clove *d;
                            if (map_find(defaults, mk_sym(local), &d))
                                v = eval(scope, d);
                        }
                        env_define(scope, local, v);
                    }
                    continue;
                }
                if (dir == KW_STRS || dir == KW_SYMS) {
                    /* {:strs [a b]} → (get m "a"); {:syms [a b]} → (get m 'a) */
                    if (spec == NIL || spec->tag != CLOVE_VECTOR)
                        clove_error("destructure: :%s needs a vector of symbols", k->as.kw);
                    bool syms = (dir == KW_SYMS);
                    for (size_t j = 0; j < vec_len(spec); j++) {
                        Clove *elt = vec_nth(spec, j);
                        if (elt == NIL) continue;
                        const char *nm = sym_name(elt, syms ? ":syms" : ":strs");
                        if (kns) nm = intern_qual_n(kns, knl, bare_name(nm), strlen(bare_name(nm)));
                        const char *slash = syms ? strrchr(nm, '/') : NULL;
                        const char *local = (slash && slash[1])
                                            ? intern(slash + 1, strlen(slash + 1)) : nm;
                        Clove *key = syms ? mk_sym(nm) : mk_str(nm, strlen(nm));
                        Clove *v = NIL;
                        bool found = value != NIL && value->tag == CLOVE_MAP &&
                                     map_find(value, key, &v);
                        if (!found && defaults && defaults->tag == CLOVE_MAP) {
                            Clove *d;
                            if (map_find(defaults, mk_sym(local), &d)) v = eval(scope, d);
                        }
                        env_define(scope, local, v);
                    }
                    continue;
                }
                clove_error("destructure: unsupported map directive :%s", k->as.kw);
            }
            /* {binding-form lookup-key} — the key is evaluated (a keyword self-
             * evaluates, but a symbol key is written quoted: {n '?n} looks up the
             * symbol ?n, not the literal form (quote ?n)). */
            Clove *key = eval(scope, spec);
            Clove *v = NIL;
            /* Clojure semantics: the lookup is (get value key) — maps by key,
             * vectors by integer index, sorted maps through their comparator. */
            bool found = false;
            if (value != NIL) {
                if (value->tag == CLOVE_MAP) found = map_find(value, key, &v);
                else if (value->tag == CLOVE_VECTOR) {
                    int64_t i;
                    if (int_value(key, &i) && i >= 0 && (size_t)i < vec_len(value)) {
                        v = vec_nth(value, (size_t)i); found = true;
                    }
                } else if (value->tag == CLOVE_SORTED && value->as.sorted.is_map)
                    found = sorted_get(scope, value, key, &v);
            }
            if (!found && defaults && defaults->tag == CLOVE_MAP && k->tag == CLOVE_SYMBOL) {
                Clove *d;
                if (map_find(defaults, k, &d)) v = eval(scope, d);
            }
            destructure(scope, k, v);
        }
        return;
    }
    clove_error("unsupported binding form");
}

/* Bind an arity's params to argv. Each param may be any destructuring
 * pattern; '&' collects the remaining args as a (freshly built) list. */
/* [& {:keys [a b]}] kwargs: turn the trailing args (k1 v1 k2 v2 ..) into a map
 * so the map pattern can bind them. A lone trailing map is used as-is (the
 * Clojure 1.11 (f {:a 1}) form). */
static Clove *kvseq_to_map(Clove *s) {
    if (s != NIL && s->tag == CLOVE_LIST && s->as.cons.tail == NIL &&
        s->as.cons.head != NIL && s->as.cons.head->tag == CLOVE_MAP)
        return s->as.cons.head;
    Clove *m = mk_map();
    for (; s != NIL && s->tag == CLOVE_LIST && s->as.cons.tail != NIL &&
           s->as.cons.tail->tag == CLOVE_LIST;
         s = s->as.cons.tail->as.cons.tail)
        m = map_assoc(m, s->as.cons.head, s->as.cons.tail->as.cons.head);
    return m;
}

static void bind_params(CloveEnv *call, Clove *params, Clove **argv, int nargs) {
    Clove *p = params;
    int i = 0;
    while (p && p->tag == CLOVE_LIST) {
        Clove *pat = p->as.cons.head;
        if (pat->tag == CLOVE_SYMBOL && pat->as.sym == sym_amp()) {
            Clove *restl = NIL, **t = &restl;
            for (int j = i; j < nargs; j++) {
                *t = mk_cons(argv[j], NIL);
                t = &(*t)->as.cons.tail;
            }
            Clove *restpat = p->as.cons.tail->as.cons.head;
            destructure(call, restpat,
                        (restpat != NIL && restpat->tag == CLOVE_MAP)
                        ? kvseq_to_map(restl) : restl);
            return;
        }
        if (i >= nargs) clove_error("not enough arguments");
        destructure(call, pat, argv[i++]);
        p = p->as.cons.tail;
    }
    if (i < nargs) clove_error("too many arguments");
}

static void arity_info(Clove *params, size_t *fixed, bool *variadic) {
    *fixed = 0; *variadic = false;
    for (Clove *p = params; p && p->tag == CLOVE_LIST; p = p->as.cons.tail) {
        Clove *h = p->as.cons.head;
        if (h->tag == CLOVE_SYMBOL && h->as.sym == sym_amp()) { *variadic = true; return; }
        (*fixed)++;
    }
}

/* Symbol resolution with per-cell caching: locals (slot envs) shadow;
 * root hits memoize a stable Binding* on the symbol cell. Shared by the
 * tree-walker and the VM's VOP_SYM. */
/* Root binding lookup: home-ns qualification first (library isolation),
 * then bare, then the (require :as) alias fallback. Shared by the
 * tree-walker's resolve_symbol and the compiler's vm_resolve_maybe —
 * copy-drift between those two paths already shipped one bug.
 * public_only: refuse a ^:private def reached from a FOREIGN namespace
 * (plain symbol evaluation). Var access (#'a/x, resolve) passes false —
 * Clojure's @#'a/x escape hatch. The home-ns path needs no check: home_ns
 * equals the def's own ns by construction. */
static bool private_denied(const char *qual, const char *home_ns) {
    const char *slash = strchr(qual, '/');
    if (!slash || !is_private_def(qual)) return false;
    size_t plen = (size_t)(slash - qual);
    return !(home_ns && strlen(home_ns) == plen && !memcmp(home_ns, qual, plen));
}
static Binding *root_find(CloveEnv *root, const char *name, const char *home_ns,
                          bool public_only) {
    if (home_ns) {
        const char *qual = intern_qual(home_ns, name);
        { Binding *b = root_binding(root, qual); if (b) return b; }
        /* refer alias: <home-ns>/name -> <source-ns>/name (shared global) */
        for (int i = 0; i < n_refers; i++)
            if (refer_from[i] == qual)
                { Binding *b = root_binding(root, refer_to[i]); if (b) return b; }
    }
    {
        Binding *b = root_binding(root, name);
        if (b) {
            if (public_only && n_private_defs && private_denied(name, home_ns))
                clove_error("var: %s is not public", name);
            return b;
        }
    }
    /* refer alias on an already-qualified name */
    for (int i = 0; i < n_refers; i++)
        if (refer_from[i] == name)
            { Binding *b = root_binding(root, refer_to[i]); if (b) return b; }
    /* clojure.core / cljs.core / clojure.lang qualified names resolve to the
     * bare global (clove's core lives in the flat global namespace). Lets code
     * (and macroexpansions) that fully-qualify core refer to clove's builtins. */
    {
        const char *slash = strchr(name, '/');
        if (slash && slash != name) {
            size_t plen = (size_t)(slash - name);
            if ((plen == 12 && !memcmp(name, "clojure.core", 12)) ||
                (plen == 9  && !memcmp(name, "cljs.core", 9)) ||
                (plen == 12 && !memcmp(name, "clojure.lang", 12)) ||
                (plen == 4  && !memcmp(name, "user", 4))) {   /* user defs are bare */
                const char *bare = intern(slash + 1, strlen(slash + 1));
                { Binding *b = root_binding(root, bare); if (b) return b; }
            }
        }
    }
    /* alias fallback: m/foo -> <full-ns>/foo -> bare foo; the qualified
     * def must win over any bare global (two passes) */
    {
        const char *slash = strchr(name, '/');
        if (slash && slash != name) {
            const char *pre = intern(name, (size_t)(slash - name));
            const char *full = alias_lookup(pre, home_ns);
            if (full) {
                const char *qual = intern_qual(full, slash + 1);
                const char *bare = intern(slash + 1, strlen(slash + 1));
                Binding *qb = root_binding(root, qual);
                if (qb) {
                    if (public_only && n_private_defs &&
                        private_denied(qual, home_ns))
                        clove_error("var: %s is not public", qual);
                    return qb;
                }
                { Binding *b = root_binding(root, bare); if (b) return b; }
            }
        }
    }
    /* JVM-qualified type/ctor name (sci.lang.Var, sci.lang.Var., java.io.Writer):
     * clove stores a deftype's name/ctor as ns/Name (slash) via home-ns stamping,
     * so map the "." before the Capitalized class segment to "/" and retry. */
    if (!strchr(name, '/')) {
        for (const char *p = name; *p; p++) {
            if (*p == '.' && p[1] >= 'A' && p[1] <= 'Z') {
                size_t pre = (size_t)(p - name);
                {
                    const char *q = intern_qual_n(name, pre, p + 1, strlen(p + 1));
                    { Binding *b = root_binding(root, q); if (b) return b; }
                }
                break;
            }
        }
    }
    /* a qualified constructor name (pkg.Class.) resolves to the bare Class.
     * ctor — clove registers host constructors under the short class name. */
    {
        size_t ln = strlen(name);
        if (ln > 1 && name[ln - 1] == '.') {
            const char *lastdot = NULL;
            for (const char *p = name; p < name + ln - 1; p++)
                if (*p == '.') lastdot = p;
            if (lastdot) {
                const char *shortn = intern(lastdot + 1, strlen(lastdot + 1));
                { Binding *b = root_binding(root, shortn); if (b) return b; }
            }
        }
    }
    /* Host-class fallback: an unresolved DOTTED, Capitalized-last-segment name
     * (e.g. sci.lang.IVar, java.io.Writer) is a JVM class clove has no instance
     * of. Synthesize (and memoize) a keyword token so references to it resolve
     * — protocol extensions / prefer-method / instance? on it become harmless
     * no-ops. (Bare Capitalized names like Object are stubbed explicitly.) */
    {
        const char *dot = strrchr(name, '.');
        if (dot && dot[1] >= 'A' && dot[1] <= 'Z' && !strchr(name, '/')) {
            env_define(root, name, mk_kw(name));
            { Binding *b = root_binding(root, name); if (b) return b; }
        }
    }
    return NULL;
}

/* Enter a namespace: the reader stamps subsequent symbols/defs with it, the
 * registry learns it (find-ns/all-ns), and the *ns* var tracks it as a
 * symbol. Shared by the ns special form, clove/in-ns*, and the load path's
 * save/restore. NULL only occurs while the preamble boots (*ns* not yet
 * def'd), so the var update is conditional on both. */
static void set_cur_ns(CloveEnv *root, const char *ns) {
    cur_reader_ns = ns;
    if (!ns) return;
    register_ns(ns);
    Binding *b = root_find(root, intern("*ns*", 4), NULL, false);
    g_ns_binding = b;
    if (b) b->value = mk_sym(ns);
}

/* True if `name` is a LOCAL binding in env — a let/loop/fn/letfn local shadowing
 * a special form (Clojure lets (letfn [(loop [..] ..)] (loop ..)) call the local).
 * Only consulted for the function-like special forms loop/let/fn, never the hot
 * syntactic ones (if/when/cond/..), so ordinary code pays nothing. */
static bool head_shadowed(CloveEnv *env, const char *name) {
    for (CloveEnv *e = env; e->parent; e = e->parent)
        if (env_local_find(e, name)) return true;
    return false;
}

static Clove *resolve_symbol(CloveEnv *env, Clove *form) {
    const char *name = form->as.symc.name;
    CloveEnv *e = env;
    for (; e->parent; e = e->parent) {
        Clove **p = env_local_find(e, name);
        if (p) return *p;
    }
    Binding *cb = form->as.symc.root_cache;
    if (cb) return cb->value;
    Binding *b = root_find(e, name, form->as.symc.home_ns, true);
    if (b) { form->as.symc.root_cache = b; return b->value; }
    err_token = name;
    clove_error("I don't know what `%s` refers to.", name);
    return NIL;
}

/* ───── Bytecode VM ──────────────────────────────────────────────────────
 *
 * Each interpreted fn arity compiles its body to a chunk on first call
 * (cached in the arity cell's meta slot). The compiler covers the hot
 * forms — if/do/let/loop/recur/and/or/when/cond, calls, literals,
 * vectors, closures, lazy-seq — and falls back two ways: VOP_EVAL
 * (tree-walk this sub-form) for rare forms, or c->ok=false (the whole
 * arity tree-walks forever) for shapes the ops can't express — recur
 * escaping through a tree-walked subform, malformed if/when/cond,
 * >255-ary calls. Correct without being complete. Macros expand at
 * compile time through apply with the expansion spliced into the source
 * (like eval); a callee that turns out to be a macro only at runtime
 * (forward ref, fn->macro redef) makes VOP_CALL deopt to eval of the
 * call-site form.
 *
 * The operand stack is the GC-rooted vstack; locals stay in slot-envs
 * (closures capture them unchanged); VOP_SYM resolves through the same
 * symbol cells, so root_cache caching carries over. Error traces inside
 * compiled bodies are coarser (no per-subform eval_stack frames). */

static Clove *make_fn(CloveEnv *env, Clove *forms, bool is_macro);
static bool form_has_user_meta(Clove *form);
static void print_to(SBuf *sb, Clove *v, bool readably);
static void str_to(SBuf *sb, Clove *v);

/* Expand a macro with &form bound to the call form for the duration — its
 * :line/:file meta is how location-aware macros (dbg) know where they are.
 * The binding is a plain root set/restore; a throw mid-expansion leaves the
 * stale form behind, which only ever mislabels the next reader of &form. */
static Clove *macro_expand1(CloveEnv *env, Clove *fn, Clove **args, int n, Clove *form) {
    CloveEnv *root = env_root(env);
    Binding *b = root_find(root, intern("&form", 5), NULL, false);
    Clove *saved = b ? b->value : NULL;
    if (b) b->value = form;
    /* Expand under the call site's HOME namespace. clove expands macros lazily
     * (first call of the enclosing fn), by which time *ns* is the CALLER's;
     * JVM Clojure expands at definition time, so a macro that reads *ns* or
     * (ns-aliases *ns*) (meander's expand-symbol, alias-qualified operator
     * symbols) must see the namespace the form was written in. Symbols record
     * that at read time (home_ns; NULL in the main script, where nothing
     * changes). ErrFrames restore it on a throw mid-expansion. */
    const char *home = NULL;
    if (form && form != NIL && form->tag == CLOVE_LIST &&
        form->as.cons.head->tag == CLOVE_SYMBOL)
        home = form->as.cons.head->as.symc.home_ns;
    const char *saved_ns = cur_reader_ns;
    Clove *saved_nsvar = NULL;
    Binding *nsb = NULL;
    bool swap_ns = home && home != saved_ns;
    if (swap_ns) {
        nsb = root_find(root, intern("*ns*", 4), NULL, false);
        saved_nsvar = nsb ? nsb->value : NULL;
        set_cur_ns(root, home);
    }
    Clove *r = apply(env, fn, args, n);
    if (swap_ns) {
        cur_reader_ns = saved_ns;
        if (nsb) nsb->value = saved_nsvar;
    }
    if (b) b->value = saved;
    return r;
}

/* Instruction = arg:24 | op:8. Sub-packings: CALL arg = call-site form
 * const:16 | argc:8; REBIND arg = unwind-depth:8 | names const:16.
 * Hence vm_compile's bails: ncode <= 0xffffff, nconst <= 0xffff. */
enum {
    VOP_NIL, VOP_TRUE, VOP_FALSE, VOP_CONST, VOP_SYM, VOP_LOCAL,
    VOP_BIND, VOP_DESTRUCT, VOP_NEWENV, VOP_POPENV, VOP_POP,
    VOP_CALL, VOP_JMP, VOP_JMPF, VOP_JMPF_KEEP, VOP_JMPT_KEEP,
    VOP_EVAL, VOP_CLOSURE, VOP_LAZY, VOP_VEC,
    VOP_REBIND, VOP_RECURFN, VOP_TAILCALL, VOP_RET
};

/* Decode the source form of a VM frame's in-flight call: pc indexes just
 * past the VOP_CALL/VOP_EVAL being dispatched, and the op's const operand
 * is the call-site form — which carries :line/:col meta from the reader. */
static Clove *vm_frame_form(VmTraceFrame *vf) {
    if (!vf->pc) return NIL;
    uint32_t ins = vf->chunk->as.chunk.code[vf->pc - 1];
    uint8_t op = ins & 0xff;
    uint32_t arg = ins >> 8;
    if (op == VOP_CALL || op == VOP_TAILCALL) return vf->chunk->as.chunk.consts[arg >> 8];
    if (op == VOP_EVAL) return vf->chunk->as.chunk.consts[arg];
    return NIL;
}

/* Lexical addressing: every simple-symbol binding records the frame it
 * lives in and its slot index within that frame, so a reference compiles
 * to VOP_LOCAL (depth, slot) — `depth` parent hops then sval[slot] — with
 * no name comparison or chain scan. A frame goes "opaque" (no indexing for
 * its own vars) the moment a destructuring bind makes the runtime slot
 * count unpredictable, or it overflows ENV_SLOTS into the binding chain;
 * those vars fall back to name-based VOP_SYM. Enclosing indexable frames
 * stay indexable — opaqueness never changes the env-chain shape, only
 * whether a var is reachable by slot. Closures compile separate chunks, so
 * captured (free) vars are never found here and resolve by name, unchanged. */
#define VMC_MAXFRAME 64
typedef struct {
    uint32_t *code; uint32_t ncode, ccap;
    Clove **consts; uint32_t nconst, kcap;
    struct { const char *name; int16_t frame; int16_t slot; } locals[256];
    int nlocals;                               /* compile-time scope names */
    int frame;                                 /* current frame nesting    */
    uint8_t frame_n[VMC_MAXFRAME];             /* slots used per frame      */
    bool frame_opaque[VMC_MAXFRAME];           /* indexing off for frame    */
    int loop_pc;                               /* innermost loop target    */
    Clove *loop_names;                          /* its binding symbols      */
    uint32_t loop_nbind;
    int loop_depth;                            /* NEWENVs since loop entry */
    bool ok;
} VmC;

/* Back-patch a forward jump's 24-bit target to the current pc. */
static void vmc_patch(VmC *c, uint32_t at) {
    if (!c->ok) return;
    c->code[at] = (c->code[at] & 0xff) | (c->ncode << 8);
}

static void vmc_emit(VmC *c, uint8_t op, uint32_t arg) {
    if (!c->ok) return;                /* doomed chunk: stop growing it */
    if (c->ncode >= c->ccap) {
        c->ccap = c->ccap ? c->ccap * 2 : 64;
        c->code = xrealloc(c->code, sizeof(uint32_t) * c->ccap);
    }
    c->code[c->ncode++] = (uint32_t)op | (arg << 8);
}

static uint32_t vmc_const(VmC *c, Clove *v) {
    if (!c->ok) return 0;              /* doomed chunk: no vstack growth */
    for (uint32_t i = 0; i < c->nconst; i++)      /* dedup (small pools) */
        if (c->consts[i] == v) return i;
    if (c->nconst >= c->kcap) {
        c->kcap = c->kcap ? c->kcap * 2 : 16;
        c->consts = xrealloc(c->consts, sizeof(Clove *) * c->kcap);
    }
    vpush(v);                  /* GC root until the chunk cell owns them */
    c->consts[c->nconst] = v;
    return c->nconst++;
}

/* A non-callable host constant: what `Class/FIELD` names (Math/PI). */
static bool is_static_field(Clove *v) {
    if (v == NULL || v == NIL) return false;
    switch (v->tag) {
        case CLOVE_INT: case CLOVE_DOUBLE: case CLOVE_BIGINT: case CLOVE_BIGDEC:
        case CLOVE_RATIO: case CLOVE_STRING: case CLOVE_BOOL: case CLOVE_CHAR: return true;
        default: return false;
    }
}

static bool vmc_local_p(VmC *c, const char *name) {
    for (int i = c->nlocals - 1; i >= 0; i--)
        if (c->locals[i].name == name) return true;
    return false;
}

/* Record a name in the current frame. `simple` symbols claim the next slot
 * (and stay indexable) until the frame goes opaque or fills ENV_SLOTS;
 * everything else records slot -1 (name-based resolution). */
static void vmc_bind_name(VmC *c, const char *name, bool simple) {
    if (c->nlocals >= 256) { c->ok = false; return; }   /* chunk bails */
    int slot = -1;
    if (c->frame < VMC_MAXFRAME) {
        if (simple && !c->frame_opaque[c->frame] &&
            c->frame_n[c->frame] < ENV_SLOTS) {
            slot = c->frame_n[c->frame]++;
        } else if (simple) {
            /* overflowed ENV_SLOTS into the binding chain — the slot
             * counter can no longer be trusted for this frame */
            c->frame_opaque[c->frame] = true;
        }
    }
    c->locals[c->nlocals].name = name;
    c->locals[c->nlocals].frame = (int16_t)c->frame;
    c->locals[c->nlocals].slot = (int16_t)slot;
    c->nlocals++;
}

/* names bound by a destructuring pattern (slot -1: order/count of the
 * runtime env_defines isn't statically known, so never indexed) */
static void vmc_pattern_locals(VmC *c, Clove *pat) {
    if (pat == NIL) return;
    if (pat->tag == CLOVE_SYMBOL) { vmc_bind_name(c, pat->as.sym, false); return; }
    if (pat->tag == CLOVE_VECTOR)
        for (size_t i = 0; i < vec_len(pat); i++)
            vmc_pattern_locals(c, vec_nth(pat, i));
    if (pat->tag == CLOVE_MAP)
        for (Clove *e = map_entry_list(pat); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            Clove *k = e->as.cons.head->as.cons.head;
            Clove *v = e->as.cons.head->as.cons.tail;
            if (k->tag == CLOVE_KEYWORD) vmc_pattern_locals(c, v);
            else vmc_pattern_locals(c, k);     /* {sym :key} */
        }
}

/* Bind a let/param pattern: simple symbol → indexable slot; anything else
 * → the frame goes opaque and its names resolve by name. */
static void vmc_bind(VmC *c, Clove *pat) {
    if (pat != NIL && pat->tag == CLOVE_SYMBOL) {
        vmc_bind_name(c, pat->as.sym, true);
    } else {
        if (c->frame < VMC_MAXFRAME) c->frame_opaque[c->frame] = true;
        vmc_pattern_locals(c, pat);
    }
}

/* Did code emitted since `from` possibly capture the current env frame
 * (a closure, a lazy thunk, or a tree-walked form)? */
static bool vmc_may_capture(VmC *c, uint32_t from) {
    if (!c->ok) return false;
    for (uint32_t i = from; i < c->ncode; i++) {
        uint8_t op = c->code[i] & 0xff;
        if (op == VOP_CLOSURE || op == VOP_LAZY || op == VOP_EVAL) return true;
    }
    return false;
}

/* Enter/leave a runtime env frame (one VOP_NEWENV / VOP_POPENV). */
static void vmc_frame_enter(VmC *c) {
    c->frame++;
    if (c->frame < VMC_MAXFRAME) {
        c->frame_n[c->frame] = 0;
        c->frame_opaque[c->frame] = false;
    }
}
static void vmc_frame_leave(VmC *c) { c->frame--; }

static bool vm_special_name(const char *s) {
    /* must stay in sync with eval_inner's special forms (no shared
     * list); the first 11 are handled explicitly in vmc_form before
     * this is consulted — listed anyway as drift insurance */
    static const char *names[26];
    if (!names[0]) {
        static const char *txt[26] = {
            "quote", "if", "do", "def", "let", "fn", "loop", "recur",
            "and", "or", "when", "cond", "defn", "defmacro", "quasiquote",
            "try", "catch", "finally", "ns", "use", "import", "binding",
            "with-redefs", "**reader-splice**", "letfn*", "set!"};
        for (int i = 0; i < 26; i++) names[i] = intern(txt[i], strlen(txt[i]));
    }
    for (int i = 0; i < 26; i++)
        if (s == names[i]) return true;
    return false;
}

/* Compile-time macro lookup: NULL when the head is shadowed by any
 * local in the compile env's chain (closure captures included — the
 * lexical shadow structure is identical for every closure sharing the
 * arities), else the full root resolution (home_ns + alias paths, the
 * same ones resolve_symbol takes) without erroring. */
/* The macro fn behind a call head, or NULL: a CLOVE_FN flagged is_macro, or
 * a Var (chain of Vars) whose root value is one. The latter is Clojure's
 * macro-alias idiom — `(def alias (var m))` + `(alter-meta! #'alias merge
 * {:macro true})` (specter's defmacroalias). Var cells here are fresh per
 * (var x) so the :macro meta cannot stick; a Var that derefs to a macro fn
 * is taken as a macro alias regardless (the JVM would otherwise invoke the
 * macro fn with the wrong arity — never a useful program). */
static Clove *macro_fn_of(CloveEnv *env, Clove *v) {
    for (int hops = 0; v && v != NIL && hops < 4; hops++) {
        if (v->tag == CLOVE_FN) return v->as.fn.is_macro ? v : NULL;
        if (v->tag != CLOVE_VAR) return NULL;
        Binding *b = root_find(env_root(env), v->as.var.name, NULL, false);
        if (!b || b->value == v) return NULL;
        v = b->value;
    }
    return NULL;
}
/* Hot-path form: FNs answer with the flag, only Vars take the lookup. */
#define IS_MACRO_HEAD(env, f) \
    ((f) != NIL && ((f)->tag == CLOVE_FN ? (f)->as.fn.is_macro \
                    : ((f)->tag == CLOVE_VAR && macro_fn_of((env), (f)) != NULL)))

static Clove *vm_resolve_maybe(CloveEnv *env, Clove *sym) {
    const char *name = sym->as.symc.name;
    CloveEnv *e = env;
    for (; e->parent; e = e->parent)
        if (env_local_find(e, name)) return NULL;     /* local shadows */
    Binding *cb = sym->as.symc.root_cache;
    if (cb) return cb->value;
    Binding *b = root_find(e, name, sym->as.symc.home_ns, true);
    return b ? b->value : NULL;
}

/* Does this form contain a (recur ...) that would belong to the
 * enclosing loop? Skips nested fn/loop/lazy-seq (they own their recur).
 * Compile-time only — guards VOP_EVAL emission inside compiled loops. */
static bool vmc_contains_recur(Clove *form) {
    static const char *S_R, *S_F, *S_L, *S_LZ;
    if (!S_R) {
        S_R = intern("recur", 5); S_F = intern("fn", 2);
        S_L = intern("loop", 4);  S_LZ = intern("lazy-seq", 8);
    }
    if (form == NIL || form == NULL) return false;
    if (form->tag == CLOVE_SYMBOL) return form->as.sym == S_R;
    if (form->tag == CLOVE_VECTOR) {
        for (size_t i = 0; i < vec_len(form); i++)
            if (vmc_contains_recur(vec_nth(form, i))) return true;
        return false;
    }
    if (form->tag != CLOVE_LIST) return false;
    Clove *h = form->as.cons.head;
    if (h != NIL && h->tag == CLOVE_SYMBOL &&
        (h->as.sym == S_F || h->as.sym == S_L || h->as.sym == S_LZ))
        return false;
    for (Clove *l = form; l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
        if (vmc_contains_recur(l->as.cons.head)) return true;
    return false;
}

/* tail = this form's value is the enclosing fn's result (so a call here is a
 * proper tail call → VOP_TAILCALL, which trampolines in apply instead of
 * recursing). Propagated through if/do/let/loop/when/cond result positions. */
/* clojure.core/let, cljs.core/let, or <alias>/let (alias naming a *.core ns)
 * all name the bare special form `let`. Returns the bare name for such a head,
 * else the name unchanged. Lets qualified core specials dispatch as specials. */
static const char *strip_core_qualifier(const char *s) {
    const char *slash = strchr(s, '/');
    if (!slash || slash == s) return s;
    size_t plen = (size_t)(slash - s);
    bool core = (plen == 12 && !memcmp(s, "clojure.core", 12)) ||
                (plen == 9  && !memcmp(s, "cljs.core", 9));
    if (!core) {
        const char *full = alias_lookup(intern(s, plen), NULL);
        if (full) core = !strcmp(full, "clojure.core") || !strcmp(full, "cljs.core");
    }
    return core ? intern(slash + 1, strlen(slash + 1)) : s;
}

static void vmc_form(VmC *c, CloveEnv *cenv, Clove *form, bool tail);

static void vmc_body(VmC *c, CloveEnv *cenv, Clove *body, bool tail) {  /* do semantics */
    if (body == NIL || body->tag != CLOVE_LIST) { vmc_emit(c, VOP_NIL, 0); return; }
    for (Clove *b = body; b && b->tag == CLOVE_LIST && c->ok; b = b->as.cons.tail) {
        bool last = b->as.cons.tail == NIL || b->as.cons.tail->tag != CLOVE_LIST;
        vmc_form(c, cenv, b->as.cons.head, tail && last);  /* only the last form is tail */
        if (!last) vmc_emit(c, VOP_POP, 0);
    }
}

static void vmc_form(VmC *c, CloveEnv *cenv, Clove *form, bool tail) {
    if (!c->ok) return;
    if (form == NIL) { vmc_emit(c, VOP_NIL, 0); return; }
    switch (form->tag) {
        case CLOVE_BOOL:
            vmc_emit(c, form->as.b ? VOP_TRUE : VOP_FALSE, 0);
            return;
        case CLOVE_INT: case CLOVE_DOUBLE: case CLOVE_STRING: case CLOVE_CHAR:
        case CLOVE_KEYWORD: case CLOVE_BIGINT: case CLOVE_RATIO: case CLOVE_BIGDEC:
        case CLOVE_FN: case CLOVE_NATIVE: case CLOVE_MAP: case CLOVE_SET:
            /* map/set literals with computed elements are rare in hot
             * bodies; constant ones are common — non-constant fall back */
            if (form->tag == CLOVE_MAP || form->tag == CLOVE_SET) {
                vmc_emit(c, VOP_EVAL, vmc_const(c, form));
                return;
            }
            vmc_emit(c, VOP_CONST, vmc_const(c, form));
            return;
        case CLOVE_SYMBOL: {
            const char *nm = form->as.sym;
            for (int i = c->nlocals - 1; i >= 0; i--) {
                if (c->locals[i].name != nm) continue;
                int slot = c->locals[i].slot;
                int depth = c->frame - c->locals[i].frame;
                if (slot >= 0 && depth >= 0 && depth <= 0xffff) {
                    vmc_emit(c, VOP_LOCAL, (uint32_t)slot | ((uint32_t)depth << 8));
                    return;
                }
                break;                   /* shadowed but not indexable */
            }
            vmc_emit(c, VOP_SYM, vmc_const(c, form));
            return;
        }
        case CLOVE_VECTOR: {
            size_t n = vec_len(form);
            if (n > 0xff || form->meta) { vmc_emit(c, VOP_EVAL, vmc_const(c, form)); return; }
            for (size_t i = 0; i < n; i++) vmc_form(c, cenv, vec_nth(form, i), false);
            vmc_emit(c, VOP_VEC, (uint32_t)n);
            return;
        }
        case CLOVE_LAZY:
            form = to_seq(form);
            if (form == NIL || form->tag != CLOVE_LIST) { vmc_form(c, cenv, form, tail); return; }
            break;  /* fall through to list handling */
        case CLOVE_LIST:
            break;
        default:
            vmc_emit(c, VOP_EVAL, vmc_const(c, form));
            return;
    }
    /* list form — realize lazy tails up front, like eval */
    {
        Clove *l = form;
        while (l->tag == CLOVE_LIST) l = l->as.cons.tail;
        if (l != NIL && l->tag == CLOVE_LAZY) form = to_seq(form);
    }
    Clove *head = form->as.cons.head;
    Clove *rest = form->as.cons.tail;
    if (head != NIL && head->tag == CLOVE_SYMBOL) {
        const char *s = strip_core_qualifier(head->as.sym);
        /* (.-field obj) / an undefined (.foo x) field access: deopt to the
         * tree-walker, which resolves it as a deftype field read */
        /* also a (.method ..) some type implements (method_noted): a global
         * .method shim must yield to the instance's own method at run time,
         * which the tree-walker checks */
        if ((s[0] == '.' && s[1] == '-' && s[2]) ||
            (s[0] == '.' && s[1] && s[1] != '-' &&
             (method_noted(s) || !root_find(env_root(cenv), s, NULL, false)))) {
            vmc_emit(c, VOP_EVAL, vmc_const(c, form));
            return;
        }
        static const char *S_QUOTE, *S_IF, *S_DO, *S_LET, *S_FN, *S_LOOP,
                          *S_RECUR, *S_AND, *S_OR, *S_WHEN, *S_COND, *S_LAZY;
        if (!S_QUOTE) {
            S_QUOTE = intern("quote", 5); S_IF = intern("if", 2);
            S_DO = intern("do", 2);       S_LET = intern("let", 3);
            S_FN = intern("fn", 2);       S_LOOP = intern("loop", 4);
            S_RECUR = intern("recur", 5); S_AND = intern("and", 3);
            S_OR = intern("or", 2);       S_WHEN = intern("when", 4);
            S_COND = intern("cond", 4);   S_LAZY = intern("lazy-seq", 8);
        }
        if (s == S_QUOTE) {
            vmc_emit(c, VOP_CONST, vmc_const(c, rest->as.cons.head));
            return;
        }
        if (s == S_IF) {
            if (rest == NIL || rest->tag != CLOVE_LIST ||
                rest->as.cons.tail == NIL) { c->ok = false; return; }
            Clove *cond = rest->as.cons.head;
            Clove *then = rest->as.cons.tail != NIL ? rest->as.cons.tail->as.cons.head : NIL;
            Clove *els = rest->as.cons.tail != NIL && rest->as.cons.tail->as.cons.tail != NIL
                        ? rest->as.cons.tail->as.cons.tail->as.cons.head : NIL;
            vmc_form(c, cenv, cond, false);
            uint32_t jf = c->ncode; vmc_emit(c, VOP_JMPF, 0);
            vmc_form(c, cenv, then, tail);
            uint32_t je = c->ncode; vmc_emit(c, VOP_JMP, 0);
            vmc_patch(c, jf);
            vmc_form(c, cenv, els, tail);
            vmc_patch(c, je);
            return;
        }
        if (s == S_DO) { vmc_body(c, cenv, rest, tail); return; }
        if (s == S_WHEN) {
            if (rest == NIL || rest->tag != CLOVE_LIST) { c->ok = false; return; }
            vmc_form(c, cenv, rest->as.cons.head, false);
            uint32_t jf = c->ncode; vmc_emit(c, VOP_JMPF, 0);
            vmc_body(c, cenv, rest->as.cons.tail, tail);
            uint32_t je = c->ncode; vmc_emit(c, VOP_JMP, 0);
            vmc_patch(c, jf);
            vmc_emit(c, VOP_NIL, 0);
            vmc_patch(c, je);
            return;
        }
        if (s == S_AND || s == S_OR) {
            if (rest == NIL || rest->tag != CLOVE_LIST) {
                vmc_emit(c, s == S_AND ? VOP_TRUE : VOP_NIL, 0);
                return;
            }
            uint32_t jumps[128]; int nj = 0;
            for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail) {
                vmc_form(c, cenv, a->as.cons.head, false);
                if (a->as.cons.tail != NIL && a->as.cons.tail->tag == CLOVE_LIST) {
                    if (nj >= 128) { c->ok = false; return; }
                    jumps[nj++] = c->ncode;
                    vmc_emit(c, s == S_AND ? VOP_JMPF_KEEP : VOP_JMPT_KEEP, 0);
                    vmc_emit(c, VOP_POP, 0);
                }
            }
            for (int i = 0; i < nj; i++) vmc_patch(c, jumps[i]);
            return;
        }
        if (s == S_COND) {
            uint32_t ends[128]; int ne = 0;
            Clove *a = rest;
            while (a && a->tag == CLOVE_LIST && a->as.cons.tail != NIL &&
                   a->as.cons.tail->tag == CLOVE_LIST) {
                vmc_form(c, cenv, a->as.cons.head, false);
                uint32_t jf = c->ncode; vmc_emit(c, VOP_JMPF, 0);
                vmc_form(c, cenv, a->as.cons.tail->as.cons.head, tail);
                if (ne >= 128) { c->ok = false; return; }
                ends[ne++] = c->ncode; vmc_emit(c, VOP_JMP, 0);
                vmc_patch(c, jf);
                a = a->as.cons.tail->as.cons.tail;
            }
            if (a != NIL && a->tag == CLOVE_LIST) { c->ok = false; return; }
            vmc_emit(c, VOP_NIL, 0);
            for (int i = 0; i < ne; i++) vmc_patch(c, ends[i]);
            return;
        }
        if (s == S_LET) {
            Clove *bv = rest->as.cons.head;
            if (bv == NIL || bv->tag != CLOVE_VECTOR || vec_len(bv) % 2 != 0) {
                c->ok = false; return;
            }
            int save_locals = c->nlocals;
            c->loop_depth++;
            vmc_emit(c, VOP_NEWENV, 0);
            vmc_frame_enter(c);
            int extra = 0;                /* frames opened after a capture */
            uint32_t frame_pc = c->ncode;
            for (size_t i = 0; i < vec_len(bv); i += 2) {
                Clove *pat = vec_nth(bv, i);
                vmc_form(c, cenv, vec_nth(bv, i + 1), false);
                if (vmc_may_capture(c, frame_pc)) {
                    /* a closure may hold this frame: later bindings go in a
                     * child so (let [x 1 f (fn [] x) x 2] (f)) stays 1 */
                    vmc_emit(c, VOP_NEWENV, 0);
                    vmc_frame_enter(c);
                    c->loop_depth++;
                    extra++;
                    frame_pc = c->ncode;
                }
                if (pat != NIL && pat->tag == CLOVE_SYMBOL)
                    vmc_emit(c, VOP_BIND, vmc_const(c, pat));
                else
                    vmc_emit(c, VOP_DESTRUCT, vmc_const(c, pat));
                vmc_bind(c, pat);
            }
            vmc_body(c, cenv, rest->as.cons.tail, tail);
            for (int x = 0; x <= extra; x++) {
                vmc_emit(c, VOP_POPENV, 0);
                vmc_frame_leave(c);
                c->loop_depth--;
            }
            c->nlocals = save_locals;
            return;
        }
        if (s == S_LOOP) {
            Clove *bv = rest->as.cons.head;
            if (bv == NIL || bv->tag != CLOVE_VECTOR || vec_len(bv) % 2 != 0) {
                c->ok = false; return;
            }
            for (size_t i = 0; i < vec_len(bv); i += 2)
                if (vec_nth(bv, i)->tag != CLOVE_SYMBOL) {
                    /* pattern loops: let eval desugar+splice at runtime */
                    vmc_emit(c, VOP_EVAL, vmc_const(c, form));
                    return;
                }
            int save_locals = c->nlocals;
            int save_pc = c->loop_pc;
            Clove *save_names = c->loop_names;
            uint32_t save_nb = c->loop_nbind;
            int save_depth = c->loop_depth;
            vmc_emit(c, VOP_NEWENV, 0);
            vmc_frame_enter(c);
            Clove *names = NIL, **t = &names;
            for (size_t i = 0; i < vec_len(bv); i += 2) {
                Clove *sym = vec_nth(bv, i);
                vmc_form(c, cenv, vec_nth(bv, i + 1), false);
                vmc_emit(c, VOP_BIND, vmc_const(c, sym));
                vmc_bind_name(c, sym->as.sym, true);
                *t = mk_cons(sym, NIL);
                t = &(*t)->as.cons.tail;
            }
            c->loop_names = names;
            vmc_const(c, names);              /* root it on the vstack */
            c->loop_nbind = (uint32_t)(vec_len(bv) / 2);
            c->loop_pc = (int)c->ncode;
            c->loop_depth = 0;
            vmc_body(c, cenv, rest->as.cons.tail, tail);
            vmc_emit(c, VOP_POPENV, 0);
            vmc_frame_leave(c);
            c->loop_pc = save_pc;
            c->loop_names = save_names;
            c->loop_nbind = save_nb;
            c->loop_depth = save_depth;
            c->nlocals = save_locals;
            return;
        }
        if (s == S_RECUR) {
            uint32_t n = 0;
            for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail) {
                vmc_form(c, cenv, a->as.cons.head, false);
                n++;
            }
            if (c->loop_pc >= 0) {
                if (n != c->loop_nbind) { c->ok = false; return; }
                if (c->loop_depth > 0xff) { c->ok = false; return; }
                vmc_emit(c, VOP_REBIND,
                         vmc_const(c, c->loop_names) | ((uint32_t)c->loop_depth << 16));
                vmc_emit(c, VOP_JMP, (uint32_t)c->loop_pc);
            } else {
                if (n > 0xff) { c->ok = false; return; }  /* recur.n is u8 */
                vmc_emit(c, VOP_RECURFN, n);
                vmc_emit(c, VOP_RET, 0);
            }
            return;
        }
        if (s == S_FN) {
            /* named fns get name-stripping in the tree-walk path, and a fn
             * form's metadata is attached there */
            if ((rest != NIL && rest->as.cons.head->tag == CLOVE_SYMBOL) ||
                form_has_user_meta(form)) {
                vmc_emit(c, VOP_EVAL, vmc_const(c, form));
                return;
            }
            vmc_emit(c, VOP_CLOSURE, vmc_const(c, rest));
            return;
        }
        if (s == S_LAZY) {
            /* thunk forms = ([] body...) — same shape SYM_LAZY_SEQ builds */
            vmc_emit(c, VOP_LAZY, vmc_const(c, mk_cons(mk_empty_vec(), rest)));
            return;
        }
        if (vm_special_name(s)) {            /* def/try/quasiquote/ns/... */
            /* a recur for OUR loop inside a tree-walked subform would
             * surface as a sentinel value and rebind the fn params —
             * tree-walk the whole body instead (rare; (try (recur))
             * is illegal in JVM Clojure anyway) */
            if (c->loop_pc >= 0 && vmc_contains_recur(form)) { c->ok = false; return; }
            vmc_emit(c, VOP_EVAL, vmc_const(c, form));
            return;
        }
        /* compile-time macro expansion, spliced like eval does;
         * any local shadowing the name suppresses it (vm_resolve_maybe
         * scans the compile env chain AND c's own body locals below) */
        Clove *mfn = vmc_local_p(c, s) ? NULL : vm_resolve_maybe(cenv, head);
        mfn = macro_fn_of(cenv, mfn);
        if (mfn) {
            size_t base = vsp;
            for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail)
                vpush(a->as.cons.head);
            Clove *expansion = macro_expand1(cenv, mfn, &vstack[base], (int)(vsp - base), form);
            vsp = base;
            if (expansion != NIL && expansion->tag == CLOVE_LIST) {
                form->as.cons.head = expansion->as.cons.head;
                form->as.cons.tail = expansion->as.cons.tail;
            }
            vmc_const(c, expansion);          /* keep rooted */
            vmc_form(c, cenv, expansion, tail);
            return;
        }
    }
    /* (Math/PI): a static FIELD in call position is its value (JVM interop) */
    if (rest == NIL && head->tag == CLOVE_SYMBOL && strchr(head->as.sym, '/') &&
        !vmc_local_p(c, head->as.sym) && is_static_field(vm_resolve_maybe(cenv, head))) {
        vmc_form(c, cenv, head, tail);
        return;
    }
    /* ordinary call: head expr, args, CALL n. The arg also carries the
     * call-site form's const index so a callee that turns out to be a
     * macro at runtime (forward ref, fn->macro redef) deopts to eval.
     * In tail position emit VOP_TAILCALL, which trampolines in apply
     * (replaces the frame) instead of recursing — proper tail calls. */
    {
        uint32_t n = 0;
        vmc_form(c, cenv, head, false);
        for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail) {
            vmc_form(c, cenv, a->as.cons.head, false);
            n++;
        }
        if (n > 0xff) { c->ok = false; return; }
        vmc_emit(c, tail ? VOP_TAILCALL : VOP_CALL, n | (vmc_const(c, form) << 8));
    }
}

/* A leaf body never lets its call frame escape: no closure or lazy-seq
 * captures it, no tree-walked subform sees it, and it opens no let/loop frame
 * (whose env would point back at it). apply then gives the call a frame on
 * the C stack instead of a heap env. A call that turns out to be a macro
 * only at runtime evaluates the source form; the VM moves the frame to the
 * heap first (vm_frame_to_heap). */
static bool vm_chunk_leaf(const uint32_t *code, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint8_t op = code[i] & 0xff;
        if (op == VOP_CLOSURE || op == VOP_LAZY || op == VOP_EVAL || op == VOP_NEWENV)
            return false;
    }
    return true;
}

/* Compile one arity body. Returns a chunk cell, or NULL (caller falls
 * back to the tree-walker permanently). */
static Clove *vm_compile(CloveEnv *cenv, Clove *params, Clove *body) {
    VmC c;
    memset(&c, 0, sizeof c);
    c.ok = true;
    c.loop_pc = -1;
    size_t base = vsp;                 /* consts rooted here during build */
    for (Clove *p = params; p && p->tag == CLOVE_LIST; p = p->as.cons.tail) {
        Clove *pe = p->as.cons.head;
        if (pe->tag == CLOVE_SYMBOL && pe->as.sym == sym_amp()) {
            /* the rest binding lands in the next slot (one env_define);
             * a destructuring rest makes the param frame opaque */
            Clove *tail = p->as.cons.tail;
            if (tail != NIL && tail->tag == CLOVE_LIST)
                vmc_bind(&c, tail->as.cons.head);
            break;
        }
        vmc_bind(&c, pe);
    }
    vmc_body(&c, cenv, body, true);        /* the fn body is in tail position */
    vmc_emit(&c, VOP_RET, 0);
    if (!c.ok || c.ncode > 0xffffff || c.nconst > 0xffff) {
        if (getenv("CLOVE_VM_LOG") && body != NIL && body->tag == CLOVE_LIST) {
            SBuf sb = {0};
            print_to(&sb, body->as.cons.head, true);
            fprintf(stderr, "[vm] compile bail: %.80s%s\n",
                    sb.data ? sb.data : "", sb.len > 80 ? "…" : "");
            free(sb.data);
        }
        free(c.code); free(c.consts);
        vsp = base;
        return NULL;
    }
    Clove *chunk = alloc(CLOVE_CHUNK);   /* consts still vstack-rooted here */
    /* counted for byte-pressure consistency with vec tails / HAMT kids,
     * though chunks are effectively immortal once cached */
    gc_extra_bytes += sizeof(uint32_t) * c.ncode + sizeof(Clove *) * c.nconst;
    chunk->as.chunk.code = c.code;
    chunk->as.chunk.consts = c.consts;
    chunk->as.chunk.ncode = c.ncode;
    chunk->as.chunk.nconst = (uint16_t)c.nconst;
    chunk->as.chunk.leaf = vm_chunk_leaf(c.code, c.ncode);
    vsp = base;
    return chunk;
}

/* A heap copy of a leaf call's stack frame, for code that may capture it. */
static __attribute__((noinline)) CloveEnv *vm_frame_to_heap(CloveEnv *se) {
    CloveEnv *e = env_new(se->parent);
    for (int i = 0; i < se->nslots; i++) {
        e->sname[i] = se->sname[i];
        e->sval[i] = se->sval[i];
    }
    e->nslots = se->nslots;
    return e;
}

/* Out of line: the slot pointer would otherwise sit in vm_run's frame
 * (unoptimized builds give it a slot of its own) and keep the loop's last
 * frame, and everything bound in it, alive for the rest of the body. */
static __attribute__((noinline)) void env_set_local(CloveEnv *e, const char *name, Clove *v) {
    Clove **p = env_local_find(e, name);
    if (p) *p = v;
}

static Clove *vm_run(CloveEnv *env_in, Clove *chunk) {
    uint32_t *code = chunk->as.chunk.code;
    Clove **K = chunk->as.chunk.consts;
    uint32_t pc = 0;
    size_t base = vsp;
    /* volatile: env and the chunk itself must stay visible to the
     * conservative GC scan — code/K are interior malloc pointers the
     * scan can't see, so the chunk cell is their only root here. */
    Clove * volatile chunk_keep = chunk;
    (void)chunk_keep;
    int tslot = vm_tsp < VM_TRACE_MAX ? vm_tsp : -1;
    vm_tsp++;
    if (tslot >= 0) {
        vm_trace[tslot].chunk = chunk;
        vm_trace[tslot].pc = 0;
        vm_trace[tslot].esp = eval_sp;
    }
    CloveEnv * volatile env_keep = env_in;
    CloveEnv *env = env_in;
    uint32_t ins, a;
    /* Dispatch: threaded code (one indirect jump per op — far better branch
     * prediction than a switch's single shared jump) on GCC/Clang via
     * labels-as-values; a plain switch everywhere else. The op bodies below
     * are written once and shared by both via the VM_CASE/VM_NEXT macros. */
#if defined(__GNUC__)
    static const void *const vmlbl[] = {
        [VOP_NIL]=&&op_VOP_NIL, [VOP_TRUE]=&&op_VOP_TRUE, [VOP_FALSE]=&&op_VOP_FALSE,
        [VOP_CONST]=&&op_VOP_CONST, [VOP_SYM]=&&op_VOP_SYM, [VOP_LOCAL]=&&op_VOP_LOCAL,
        [VOP_BIND]=&&op_VOP_BIND, [VOP_DESTRUCT]=&&op_VOP_DESTRUCT, [VOP_NEWENV]=&&op_VOP_NEWENV,
        [VOP_POPENV]=&&op_VOP_POPENV, [VOP_POP]=&&op_VOP_POP, [VOP_CALL]=&&op_VOP_CALL,
        [VOP_JMP]=&&op_VOP_JMP, [VOP_JMPF]=&&op_VOP_JMPF, [VOP_JMPF_KEEP]=&&op_VOP_JMPF_KEEP,
        [VOP_JMPT_KEEP]=&&op_VOP_JMPT_KEEP, [VOP_EVAL]=&&op_VOP_EVAL, [VOP_CLOSURE]=&&op_VOP_CLOSURE,
        [VOP_LAZY]=&&op_VOP_LAZY, [VOP_VEC]=&&op_VOP_VEC, [VOP_REBIND]=&&op_VOP_REBIND,
        [VOP_RECURFN]=&&op_VOP_RECURFN, [VOP_TAILCALL]=&&op_VOP_TAILCALL, [VOP_RET]=&&op_VOP_RET,
    };
    #define VM_CASE(op) op_##op:
    #define VM_NEXT()   do { ins = code[pc++]; a = ins >> 8; goto *vmlbl[ins & 0xff]; } while (0)
    VM_NEXT();
#else
    #define VM_CASE(op) case op:
    #define VM_NEXT()   break
    for (;;) {
        ins = code[pc++];
        a = ins >> 8;
        switch (ins & 0xff) {
#endif
            VM_CASE(VOP_NIL)   vpush(NIL); VM_NEXT();
            VM_CASE(VOP_TRUE)  vpush(TRUE); VM_NEXT();
            VM_CASE(VOP_FALSE) vpush(FALSE); VM_NEXT();
            VM_CASE(VOP_CONST) vpush(K[a]); VM_NEXT();
            VM_CASE(VOP_SYM)   vpush(resolve_symbol(env, K[a])); VM_NEXT();
            VM_CASE(VOP_LOCAL) {
                /* lexical address: `depth` parent hops, then sval[slot] */
                CloveEnv *e = env;
                for (uint32_t d = a >> 8; d; d--) e = e->parent;
                vpush(e->sval[a & 0xff]);
                VM_NEXT();
            }
            VM_CASE(VOP_BIND)
                env_define(env, K[a]->as.sym, vstack[vsp - 1]);
                vsp--;
                STACK_SCRUB_HERE();   /* as between tree-walked let bindings */
                VM_NEXT();
            VM_CASE(VOP_DESTRUCT)
                destructure(env, K[a], vstack[vsp - 1]);
                vsp--;
                STACK_SCRUB_HERE();
                VM_NEXT();
            VM_CASE(VOP_NEWENV) env = env_new(env); env_keep = env; VM_NEXT();
            VM_CASE(VOP_POPENV) env = env->parent; env_keep = env; VM_NEXT();
            VM_CASE(VOP_POP)    vsp--; STACK_SCRUB_HERE(); VM_NEXT();   /* between body forms */
            VM_CASE(VOP_CALL) {
                uint32_t n = a & 0xff;
                Clove *f = vstack[vsp - n - 1];
                Clove *r;
                if (IS_MACRO_HEAD(env, f)) {
                    /* late-resolved macro: deopt to eval of the source
                     * form (expands + splices, same as the tree-walk) */
                    if (getenv("CLOVE_VM_LOG")) {
                        SBuf sb = {0};
                        print_to(&sb, K[a >> 8], true);
                        fprintf(stderr, "[vm] macro deopt: %.60s\n", sb.data ? sb.data : "");
                        free(sb.data);
                    }
                    vsp -= n + 1;
                    if (env->onstack) env_keep = env = vm_frame_to_heap(env);
                    r = eval(env, K[a >> 8]);
                } else {
                    if (g_interrupt) { g_interrupt = 0; clove_error("interrupted"); }
                    /* mark the in-flight call for error traces. Deliberately
                     * never cleared: a raise at a non-recording op (unresolved
                     * sym, destructure) then shows the body's previous call —
                     * nearby — instead of paying a second store per call. */
                    if (tslot >= 0) vm_trace[tslot].pc = pc;
                    r = apply(env, f, &vstack[vsp - n], (int)n);
                    vsp -= n + 1;
                }
                vpush(r);
                VM_NEXT();
            }
            VM_CASE(VOP_JMP)  pc = a; VM_NEXT();
            VM_CASE(VOP_JMPF) if (!is_truthy(vstack[--vsp])) pc = a; VM_NEXT();
            VM_CASE(VOP_JMPF_KEEP) if (!is_truthy(vstack[vsp - 1])) pc = a; VM_NEXT();
            VM_CASE(VOP_JMPT_KEEP) if (is_truthy(vstack[vsp - 1])) pc = a; VM_NEXT();
            VM_CASE(VOP_EVAL) { if (tslot >= 0) vm_trace[tslot].pc = pc; vpush(eval(env, K[a])); } VM_NEXT();
            VM_CASE(VOP_CLOSURE) vpush(make_fn(env, K[a], false)); VM_NEXT();
            VM_CASE(VOP_LAZY) {
                Clove *t = make_fn(env, K[a], false);
                Clove *l = alloc(CLOVE_LAZY);
                l->as.lazy.thunk = t;
                vpush(l);
                VM_NEXT();
            }
            VM_CASE(VOP_VEC) {
                /* up to 32 elements fit the tail: one cell, no conj chain */
                Clove *v = a == 0 ? mk_empty_vec()
                         : a <= 32 ? vec_cell(NULL, 0, a, &vstack[vsp - a], (uint8_t)a, NULL)
                         : mk_vector(&vstack[vsp - a], a);
                vsp -= a;
                vpush(v);
                VM_NEXT();
            }
            VM_CASE(VOP_REBIND) {
                /* arg: low 16 = names-list const idx, high 8 = NEWENVs to
                 * unwind (recur from inside nested lets) */
                uint32_t k = a & 0xffff, depth = a >> 16;
                for (uint32_t d = 0; d < depth; d++) env = env->parent;
                uint32_t n = 0;
                for (Clove *nm = K[k]; nm && nm->tag == CLOVE_LIST; nm = nm->as.cons.tail) n++;
                Clove **vals = &vstack[vsp - n];
                if (env->captured) {
                    /* a closure captured this frame — rebind into a FRESH one
                     * so the closure keeps THIS iteration's values (the
                     * tree-walker loop does the same). A plain loop's frame
                     * holds exactly the loop names, all rewritten here from
                     * the vstack, so nothing is read from the old frame. */
                    env = env_new(env->parent);  /* vals stay vstack-rooted */
                    uint32_t i = 0;
                    for (Clove *nm = K[k]; nm && nm->tag == CLOVE_LIST; nm = nm->as.cons.tail, i++)
                        env_define(env, nm->as.cons.head->as.sym, vals[i]);
                } else {
                    uint32_t i = 0;
                    for (Clove *nm = K[k]; nm && nm->tag == CLOVE_LIST; nm = nm->as.cons.tail, i++)
                        env_set_local(env, nm->as.cons.head->as.sym, vals[i]);
                }
                env_keep = env;
                vsp -= n;
                VM_NEXT();
            }
            VM_CASE(VOP_RECURFN) {
                Clove *r = alloc(CLOVE_RECUR);
                Clove **vals = r->as.recur.iv;
                if (a > 3) {
                    vals = xmalloc(sizeof(Clove *) * a);
                    r->as.recur.iv[0] = (Clove *)vals;
                    r->as.recur.spill = true;
                }
                for (uint32_t i = 0; i < a; i++)
                    vals[i] = vstack[vsp - a + i];   /* no alloc: safe to */
                r->as.recur.n = (uint8_t)a;          /* set n once after */
                vsp -= a;
                vpush(r);
                VM_NEXT();
            }
            VM_CASE(VOP_TAILCALL) {
                /* (f a b) in tail position: build a recur sentinel carrying the
                 * args, with the TARGET fn in meta. apply's loop re-dispatches
                 * to it instead of recursing — a proper tail call. */
                uint32_t n = a & 0xff;
                Clove *f = vstack[vsp - n - 1];
                if (IS_MACRO_HEAD(env, f)) {
                    vsp -= n + 1;                    /* late macro: deopt, no TCO */
                    if (env->onstack) env_keep = env = vm_frame_to_heap(env);
                    vpush(eval(env, K[a >> 8]));
                    VM_NEXT();
                }
                if (f->tag != CLOVE_FN && f->tag != CLOVE_VAR) {
                    /* a native (or keyword, map ...) adds no interpreted
                     * frame to elide: call it as VOP_CALL does, without
                     * allocating a sentinel */
                    if (g_interrupt) { g_interrupt = 0; clove_error("interrupted"); }
                    if (tslot >= 0) vm_trace[tslot].pc = pc;
                    Clove *r = apply(env, f, &vstack[vsp - n], (int)n);
                    vsp -= n + 1;
                    vpush(r);
                    VM_NEXT();
                }
                g_tc_form = K[a >> 8];               /* trace frame for the trampoline */
                Clove *r = alloc(CLOVE_RECUR);         /* args still rooted on the vstack */
                Clove **vals = r->as.recur.iv;
                if (n > 3) {
                    vals = xmalloc(sizeof(Clove *) * n);
                    r->as.recur.iv[0] = (Clove *)vals;
                    r->as.recur.spill = true;
                }
                for (uint32_t i = 0; i < n; i++) vals[i] = vstack[vsp - n + i];
                r->as.recur.n = (uint8_t)n;
                r->meta = f;                         /* tailcall target (NULL = self-recur) */
                vsp -= n + 1;                        /* drop args + fn */
                vpush(r);
                VM_NEXT();
            }
            VM_CASE(VOP_RET) {
                vm_tsp--;
                Clove *r = vstack[vsp - 1];
                vsp = base;
                (void)env_keep;
                return r;
            }
#if !defined(__GNUC__)
        }
    }
#endif
    #undef VM_CASE
    #undef VM_NEXT
}

/* An arity's dispatch facts, computed on its first call and cached in the
 * arity cell (arities are immutable and shared by every closure of one fn
 * form): fixed param count (bits 8+), whether it takes & rest, and whether
 * apply may fill the call frame's slots straight from argv -- every param,
 * the rest param included, a plain symbol, all within ENV_SLOTS. */
#define AR_READY    1u
#define AR_VARIADIC 2u
#define AR_SLOTS    4u
static uint32_t arity_bits(Clove *arity) {
    uint32_t b = arity->as.arity.info;
    if (b) return b;
    uint32_t fixed = 0;
    bool va = false, simple = true;
    for (Clove *p = arity->as.arity.params; p && p->tag == CLOVE_LIST; p = p->as.cons.tail) {
        Clove *pe = p->as.cons.head;
        if (pe->tag == CLOVE_SYMBOL && pe->as.sym == sym_amp()) {
            va = true;
            Clove *r = p->as.cons.tail;
            if (r == NIL || r->tag != CLOVE_LIST || r->as.cons.head->tag != CLOVE_SYMBOL)
                simple = false;
            break;
        }
        if (pe->tag != CLOVE_SYMBOL) simple = false;
        fixed++;
    }
    if (fixed + va > ENV_SLOTS) simple = false;
    b = AR_READY | (va ? AR_VARIADIC : 0) | (simple ? AR_SLOTS : 0) | (fixed << 8);
    arity->as.arity.info = b;
    return b;
}

/* If `inst` is a deftype instance (:clove/type-tagged map) whose type has a
 * method `mname` registered in clove/multi-tables, call it with the instance
 * prepended to argv and store the result in *out; return true. Else false.
 * This is how clove bridges to protocol methods a host would dispatch via an
 * interface — invoke (IFn), deref (IDeref), etc. */
/* ── user-implemented method names ──
 * Interned ".foo" names some deftype/reify/proxy/extend implements, so a call
 * (.foo obj ..) to a global .foo shim checks the instance first (see eval).
 * Only these names pay for that check: the VM compiles every other .method
 * call as an ordinary call. Pointer-hashed, open addressing, never removed. */
#define METHOD_NOTE_CAP 4096
static const char *method_notes[METHOD_NOTE_CAP];
static int n_method_notes;
static size_t method_note_slot(const char *dotted) {
    return ((uintptr_t)dotted >> 3) * 2654435761u % METHOD_NOTE_CAP;
}
static bool method_noted(const char *dotted) {
    if (n_method_notes == 0) return false;
    for (size_t i = method_note_slot(dotted); method_notes[i]; i = (i + 1) % METHOD_NOTE_CAP)
        if (method_notes[i] == dotted) return true;
    return false;
}
/* (clove/note-method! 'foo): record that some type implements foo */
static Clove *prim_note_method(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *m = argv[0];
    if (m == NIL || m->tag != CLOVE_SYMBOL) return NIL;
    char buf[256];
    int n = snprintf(buf, sizeof buf, ".%s", m->as.sym);
    if (n <= 1 || n >= (int)sizeof buf) return NIL;
    const char *dotted = intern(buf, (size_t)n);
    if (method_noted(dotted) || n_method_notes >= METHOD_NOTE_CAP / 2) return NIL;
    size_t i = method_note_slot(dotted);
    while (method_notes[i]) i = (i + 1) % METHOD_NOTE_CAP;
    method_notes[i] = dotted;
    n_method_notes++;
    return NIL;
}

/* Could any type implement mname? Callers pass a handful of literal names,
 * so their interned ".mname" is memoized by pointer. Past the note table's
 * cap nothing more is recorded, so the answer is then always maybe. */
static bool method_maybe(const char *mname) {
    static const char *lit[32], *dot[32];
    static int nlit;
    if (n_method_notes >= METHOD_NOTE_CAP / 2) return true;
    for (int i = 0; i < nlit; i++) if (lit[i] == mname) return method_noted(dot[i]);
    char buf[256];
    int n = snprintf(buf, sizeof buf, ".%s", mname);
    if (n <= 1 || n >= (int)sizeof buf) return true;
    const char *d = intern(buf, (size_t)n);
    if (nlit < 32) { lit[nlit] = mname; dot[nlit] = d; nlit++; }
    return method_noted(d);
}

/* (method self args...): out of line, so its argument buffer is not part of
 * every frame that might dispatch (prim_assoc, apply on a map ...) */
static __attribute__((noinline)) Clove *apply_with_self(CloveEnv *env, Clove *method, Clove *self,
                                                       Clove **argv, int nargs, const char *mname) {
    Clove *iargv[256];
    if (nargs + 1 > 256) clove_error("too many args to %s", mname);
    iargv[0] = self;
    for (int i = 0; i < nargs; i++) iargv[i + 1] = argv[i];
    return apply(env, method, iargv, nargs + 1);
}

static bool dispatch_deftype_method(CloveEnv *env, Clove *inst, const char *mname,
                                    Clove **argv, int nargs, Clove **out) {
    if (inst == NIL || inst->tag != CLOVE_MAP) return false;
    if (!method_maybe(mname)) return false;   /* skips a key lookup per assoc/get */
    /* cache the :clove/type keyword: this runs on every count/get-miss/assoc/nth,
     * so re-interning + re-allocating the keyword each time is pure waste. */
    static Clove *KW_CLOVE_TYPE;
    if (!KW_CLOVE_TYPE) KW_CLOVE_TYPE = mk_kw(intern("clove/type", 10));
    Clove *tykw;
    if (!map_find(inst, KW_CLOVE_TYPE, &tykw)) return false;
    Clove *msym = mk_sym(intern(mname, strlen(mname)));
    /* reify instances carry their methods on the instance (:clove/impls) and
     * register in clove/multi-tables, not deftype-methods — look there first */
    static Clove *KW_IMPLS;
    if (!KW_IMPLS) KW_IMPLS = mk_kw(intern("clove/impls", 11));
    Clove *impls, *method = NULL;
    if (!(map_find(inst, KW_IMPLS, &impls) && impls != NIL && impls->tag == CLOVE_MAP &&
          map_find(impls, msym, &method) && method != NIL)) {
        Binding *mtb = root_find(env_root(env), intern("clove/deftype-methods", 21), NULL, false);
        if (!mtb || mtb->value == NIL || mtb->value->tag != CLOVE_ATOM) return false;
        Clove *tables = mtb->value->as.atom.value, *tab;
        if (tables == NIL || tables->tag != CLOVE_MAP) return false;
        if (!map_find(tables, msym, &tab)) return false;
        if (tab == NIL || tab->tag != CLOVE_MAP) return false;
        if (!map_find(tab, tykw, &method)) return false;
    }
    *out = apply_with_self(env, method, inst, argv, nargs, mname);
    return true;
}

/* ── Dynamic binding frames ──
 * binding / with-bindings* push a frame. While it is in effect each var's
 * root Binding holds the bound value and saved[i] the value it displaced,
 * so pushing and popping are the same swap. A fiber's frames sit on top of
 * whatever its resumer has bound: switching out undoes them innermost first
 * and detaches them; switching back in re-applies them outermost first.
 * Lexical frames live on the C stack of the context that pushed them (the
 * GC scans suspended coro stacks); push-thread-bindings frames are malloc'd
 * and keep their values in a CLOVE_RECUR box listed in dyn_boxes_b. */
typedef struct DynFrame {
    struct DynFrame *prev;
    int n;
    Binding **slots;
    Clove **saved;
    Clove *box;            /* heap frames only: the cell owning saved[] */
} DynFrame;
static DynFrame *dyn_top;
static Binding *dyn_boxes_b;

static void dyn_swap(DynFrame *f) {
    for (int i = 0; i < f->n; i++) {
        Clove *t = f->slots[i]->value;
        f->slots[i]->value = f->saved[i];
        f->saved[i] = t;
    }
}

#ifdef CLOVE_HAVE_CORO
/* Leaving a fiber whose frames start above `base`: undo them and return
 * them as a detached chain (NULL if it bound nothing). */
static DynFrame *dyn_leave(DynFrame *base) {
    DynFrame *head = dyn_top == base ? NULL : dyn_top, *last = NULL;
    for (DynFrame *f = dyn_top; f && f != base; f = f->prev) { dyn_swap(f); last = f; }
    if (last) last->prev = NULL;
    dyn_top = base;
    return head;
}

static void dyn_reapply(DynFrame *f, DynFrame *base) {
    if (f->prev) dyn_reapply(f->prev, base); else f->prev = base;
    dyn_swap(f);
}

/* Entering a fiber: put its detached chain back on top of the current
 * frames. Returns the base for the matching dyn_leave. */
static DynFrame *dyn_enter(DynFrame *chain) {
    DynFrame *base = dyn_top;
    if (chain) { dyn_reapply(chain, base); dyn_top = chain; }
    return base;
}
#endif

static void dyn_pop(void) {
    DynFrame *f = dyn_top;
    dyn_swap(f);
    dyn_top = f->prev;
    if (f->box) {
        /* unlink the box from the GC list, then free the frame */
        for (Clove **p = &dyn_boxes_b->value; *p != NIL && (*p)->tag == CLOVE_LIST;
             p = &(*p)->as.cons.tail)
            if ((*p)->as.cons.head == f->box) { *p = (*p)->as.cons.tail; break; }
        free(f->slots);
        free(f);
    }
}

/* Push `fr` (saved[] holding the new values), run body or (fn argv), pop on
 * every exit path. */
static Clove *dyn_run(CloveEnv *env, DynFrame *fr, Clove *body,
                      Clove *fn, Clove **argv, int nargs) {
    fr->prev = dyn_top;
    fr->box = NULL;
    dyn_swap(fr);
    dyn_top = fr;
    ErrFrame frame;
    frame.prev = err_top;
    frame.vsp_save = vsp;
    frame.esp_save = eval_sp;
    frame.vm_tsp_save = vm_tsp; frame.ns_save = cur_reader_ns; frame.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL;
    frame.rd_line_save = rd_line;
    frame.rd_start_save = rd_line_start;
    frame.rd_file_save = rd_file_cell;
    err_top = &frame;
    Clove * volatile result = NIL;
    volatile bool threw = false;
    if (setjmp(frame.jb) == 0) {
        result = body ? eval_body(env, body) : apply(env, fn, argv, nargs);
        err_top = frame.prev;
    } else {
        err_top = frame.prev;
        vsp = frame.vsp_save;
        eval_sp = frame.esp_save;
        vm_tsp = frame.vm_tsp_save; cur_reader_ns = frame.ns_save; if (g_ns_binding && frame.nsvar_save) g_ns_binding->value = frame.nsvar_save;
        rd_line = frame.rd_line_save;
        rd_line_start = frame.rd_start_save;
        rd_file_cell = frame.rd_file_save;
        threw = true;
    }
    /* frames pushed inside and never popped go too */
    while (dyn_top && dyn_top != fr) dyn_pop();
    if (dyn_top == fr) dyn_pop();
    if (threw) clove_raise();
    return result;
}

/* Is var Binding b bound by a frame in effect? (set! needs it) */
static bool dyn_bound(Binding *b) {
    for (DynFrame *f = dyn_top; f; f = f->prev)
        for (int i = 0; i < f->n; i++)
            if (f->slots[i] == b) return true;
    return false;
}

/* ───── apply + tree-walking evaluator (special forms) ─────────────────── */

/* No arity of fn takes nargs: name the fn and list the arities it does
 * take, so the caller knows which call is wrong (not just the count). Out of
 * line so its buffer is not part of every apply frame. */
static __attribute__((noinline, noreturn)) void arity_error(Clove *fn, int nargs) {
    char ab[160]; int al = 0; ab[0] = '\0';
    for (Clove *ar = fn->as.fn.arities; ar && ar->tag == CLOVE_LIST; ar = ar->as.cons.tail) {
        uint32_t b = arity_bits(ar->as.cons.head);
        int n = snprintf(ab + al, sizeof(ab) - al, "%s%u%s",
                         al ? " " : "", (unsigned)(b >> 8), (b & AR_VARIADIC) ? "+" : "");
        if (n > 0 && al + n < (int)sizeof(ab)) al += n; else break;
    }
    const char *nm = NULL;
    if (fn->meta && fn->meta->tag == CLOVE_MAP) {
        Clove *o;
        if (map_find(fn->meta, mk_kw(intern("name", 4)), &o) &&
            o != NIL && o->tag == CLOVE_SYMBOL) nm = o->as.sym;
    }
    clove_error("no matching arity: %s called with %d arg%s (takes %s)",
               nm ? nm : "fn", nargs, nargs == 1 ? "" : "s", ab);
}

/* recur in a variadic arity passes the rest param as one value, already a
 * seq: bind it as-is, same arity. */
static __attribute__((noinline)) void bind_recur_rest(CloveEnv *call, Clove *params, Clove **argv, int nargs) {
    int i = 0;
    for (Clove *p = params; p && p->tag == CLOVE_LIST; p = p->as.cons.tail) {
        Clove *pat = p->as.cons.head;
        if (pat->tag == CLOVE_SYMBOL && pat->as.sym == sym_amp()) {
            if (nargs != i + 1)
                clove_error("recur: expected %d args, got %d", i + 1, nargs);
            destructure(call, p->as.cons.tail->as.cons.head, argv[i]);
            return;
        }
        if (i >= nargs) clove_error("recur: too few args (%d)", nargs);
        destructure(call, pat, argv[i++]);
    }
}

static Clove *apply_other(CloveEnv *env, Clove *fn, Clove **argv, int nargs);

/* Zero the stack just below the caller. The compiler's deep recursion
 * leaves the first call's env and arguments in words that later frames at
 * that depth may never overwrite; the conservative scan would keep them
 * (a lazy seq's head, and with it everything realized since) alive. */
static __attribute__((noinline)) CLOVE_NO_ASAN void stack_scrub(void) {
    char buf[8192];
    memset(buf, 0, sizeof buf);
    __asm__ __volatile__("" : : "r"(buf) : "memory");   /* keep the stores */
}
/* The same for the few frames a thunk call uses (see lazy_force). */
static __attribute__((noinline)) CLOVE_NO_ASAN void stack_scrub_small(void) {
    char buf[1024];
    memset(buf, 0, sizeof buf);
    __asm__ __volatile__("" : : "r"(buf) : "memory");
}

/* The call frame for an arity whose params fill the slots: on the C stack
 * (se) when its compiled body is a leaf, else a heap env. */
static inline CloveEnv *arity_frame(Clove *arity, CloveEnv *parent, CloveEnv *se) {
    Clove *ch = arity->meta;
    if (ch && ch->tag == CLOVE_CHUNK && ch->as.chunk.leaf) {
        se->bindings = NULL;
        se->parent = parent;
        se->gcmark = 0;
        se->gcfree = 0;
        se->nslots = 0;
        se->captured = 0;
        se->onstack = 1;
        return se;
    }
    return env_new(parent);
}

static Clove *apply_fn(CloveEnv *env, Clove *fn, Clove **argv, int nargs);

/* A native is called straight from here, with no apply frame in between:
 * a frame that only forwarded would still reserve apply_fn's locals, and
 * whatever an earlier call left in them stays visible to the conservative
 * scan for as long as the native runs ((first (filter p (iterate ..)))
 * kept the whole walk live that way under clang). */
static inline __attribute__((always_inline)) Clove *apply(CloveEnv *env, Clove *fn, Clove **argv, int nargs) {
    if (fn->tag == CLOVE_NATIVE) {
        STACK_SCRUB_HERE();
        return fn->as.native(env, argv, nargs);
    }
    return apply_fn(env, fn, argv, nargs);
}

static __attribute__((noinline)) Clove *apply_fn(CloveEnv *env, Clove *fn, Clove **argv, int nargs) {
    clove_check_stack();   /* raise a catchable error before the C stack overflows */
    /* FN is the overwhelmingly common case; everything else (Vars,
     * keywords, maps as fns ...) is out of line, keeping this frame small:
     * every interpreted call level carries it, and stale words in a big frame
     * pin dead data for the conservative scan. */
    if (fn->tag != CLOVE_FN) return apply_other(env, fn, argv, nargs);
    /* volatile: when recur swaps argv to the sentinel's (possibly heap-
     * spilled) value array, this slot is the cell's only GC root — the
     * optimizer must not elide it. */
    Clove * volatile recur_keep = NIL;
    (void)recur_keep;
    int tc_frame = -1;   /* trace-frame slot successive tail calls replace */
    Clove *recur_arity = NULL;   /* variadic arity a self-recur re-enters */
    CloveEnv senv;               /* a leaf arity's call frame (vm_chunk_leaf) */
    /* zeroed: an unused senv would otherwise hold whatever an earlier call
     * left at this depth, and the GC scans it */
    memset(&senv, 0, sizeof senv);
    for (;;) {
        Clove *chosen = NULL;
        uint32_t cb = 0;
        CloveEnv *call;
        if (recur_arity) {
            chosen = recur_arity;
            cb = arity_bits(chosen);
            recur_arity = NULL;
            if ((cb & AR_SLOTS) && (size_t)nargs == (cb >> 8) + 1) {
                call = arity_frame(chosen, fn->as.fn.env, &senv);
                Clove *p = chosen->as.arity.params;
                for (int i = 0; i < nargs - 1; i++, p = p->as.cons.tail) {
                    call->sname[i] = p->as.cons.head->as.sym;
                    call->sval[i] = argv[i];
                }
                call->sname[nargs - 1] = p->as.cons.tail->as.cons.head->as.sym;
                call->sval[nargs - 1] = argv[nargs - 1];
                call->nslots = (uint8_t)nargs;
            } else {
                call = env_new(fn->as.fn.env);
                bind_recur_rest(call, chosen->as.arity.params, argv, nargs);
            }
        } else {
            /* exact param-count match wins; variadic is the fallback */
            Clove *fallback = NULL;
            uint32_t fbb = 0;
            for (Clove *ar = fn->as.fn.arities; ar && ar->tag == CLOVE_LIST; ar = ar->as.cons.tail) {
                Clove *arity = ar->as.cons.head;
                uint32_t b = arity_bits(arity);
                if (!(b & AR_VARIADIC)) {
                    if ((size_t)nargs == (b >> 8)) { chosen = arity; cb = b; break; }
                } else if ((size_t)nargs >= (b >> 8) && !fallback) {
                    fallback = arity; fbb = b;
                }
            }
            if (!chosen) { chosen = fallback; cb = fbb; }
            if (!chosen) arity_error(fn, nargs);
            if (cb & AR_SLOTS) {
                call = arity_frame(chosen, fn->as.fn.env, &senv);
                /* fill the frame's slots straight from argv: no
                 * bind_params/destructure walk */
                int fx = (int)(cb >> 8);
                Clove *p = chosen->as.arity.params;
                for (int i = 0; i < fx; i++, p = p->as.cons.tail) {
                    call->sname[i] = p->as.cons.head->as.sym;
                    call->sval[i] = argv[i];
                }
                call->nslots = (uint8_t)fx;
                if (cb & AR_VARIADIC) {
                    Clove *restl = NIL;   /* nil when no extra args */
                    for (int j = nargs - 1; j >= fx; j--) restl = mk_cons(argv[j], restl);
                    call->sname[fx] = p->as.cons.tail->as.cons.head->as.sym;
                    call->sval[fx] = restl;
                    call->nslots = (uint8_t)(fx + 1);
                }
            } else {
                call = env_new(fn->as.fn.env);
                bind_params(call, chosen->as.arity.params, argv, nargs);
            }
        }
        /* first call compiles the body; failures pin TRUE = tree-walk.
         * TRUE is pinned BEFORE compiling: a throw mid-compilation
         * (macro expander erroring) must not retry-and-leak the
         * compiler's buffers on every subsequent call. */
        if (chosen->meta == NULL) {
            chosen->meta = TRUE;
            Clove *ch = vm_compile(call, chosen->as.arity.params,
                                  chosen->as.arity.body);
            if (ch) chosen->meta = ch;
            stack_scrub();
        }
        Clove *result = chosen->meta->tag == CLOVE_CHUNK
            ? vm_run(call, chosen->meta)
            : eval_body(call, chosen->as.arity.body);
        if (!(result && result->tag == CLOVE_RECUR)) {
            if (tc_frame >= 0) eval_sp = tc_frame;
            return result;
        }
        /* recur/tailcall: the sentinel's value array IS the next argv. */
        recur_keep = result;   /* root the cell across the next iteration */
        /* a tail call REPLACES this fn's trace frame (mirrors real frame
         * elision; recur loops stay at one slot) */
        int native_frame = -1;   /* extra trace slot for a native tail call */
        if (g_tc_form) {
            if (result->meta && result->meta->tag != CLOVE_FN) {
                /* a native does not reuse this frame, so its form goes
                 * ABOVE the current one: (defn f [x] (+ x 1)) failing in
                 * + must still show `(f ...)` in the trace */
                if (eval_sp < EVAL_STACK_MAX) {
                    native_frame = eval_sp;
                    eval_stack[eval_sp++] = g_tc_form;
                }
            } else {
                if (tc_frame < 0 && eval_sp < EVAL_STACK_MAX) tc_frame = eval_sp++;
                if (tc_frame >= 0) eval_stack[tc_frame] = g_tc_form;
            }
            g_tc_form = NULL;
        }
        argv = result->as.recur.spill
            ? (Clove **)result->as.recur.iv[0] : result->as.recur.iv;
        nargs = (int)result->as.recur.n;
        if (!result->meta && (cb & AR_VARIADIC)) recur_arity = chosen;
        if (result->meta) {    /* tail call to ANOTHER fn (meta = target) */
            Clove *newfn = result->meta;
            if (newfn->tag == CLOVE_FN) fn = newfn;         /* loop, replacing this frame */
            else {
                /* native/keyword/map: dispatch here. NOT `return apply(...)`
                 * — that C tail call lets -O2 free this frame (and the
                 * volatile recur_keep rooting the sentinel that owns argv),
                 * so the GC could reclaim the args mid-call. Reading
                 * recur_keep after the call pins the sentinel live. */
                Clove *rv = apply(env, newfn, argv, nargs);
                recur_keep = result;
                if (native_frame >= 0) eval_sp = native_frame;
                if (tc_frame >= 0) eval_sp = tc_frame;
                return rv;
            }
        }
    }
}

/* apply for everything but natives and interpreted fns: Vars, keywords,
 * maps, sets, vectors ... as functions. */
static __attribute__((noinline)) Clove *apply_other(CloveEnv *env, Clove *fn, Clove **argv, int nargs) {
    if (fn->tag == CLOVE_VAR) {     /* a Var is IFn: call its current value */
        Binding *b = root_find(env_root(env), fn->as.var.name, NULL, false);
        if (b && b->value != fn) return apply(env, b->value, argv, nargs);
        clove_error("var is unbound or not callable");
    }
    Clove *a0 = nargs > 0 ? argv[0] : NIL;
    Clove *a1 = nargs > 1 ? argv[1] : NIL;
    /* Keywords as functions: (:key m) and (:key m default). */
    if (fn->tag == CLOVE_KEYWORD) {
        if (nargs < 1 || nargs > 2) clove_error("keyword lookup takes 1 or 2 args, got %d", nargs);
        /* Clojure's Keyword.invoke is exactly RT.get, so this has to cover
         * every collection `get` covers. Matching only CLOVE_MAP here made
         * (:k (sorted-map ...)) and (:k #{:k}) read as nil instead of finding
         * the entry -- a silent wrong answer, not an error. */
        Clove *gargv[3] = { a0, fn, a1 };
        return prim_get(env, gargv, nargs > 1 ? 3 : 2);
    }
    if (fn->tag == CLOVE_MAP) {
        /* a deftype instance implementing `invoke` is callable (SCI's Var-as-fn
         * / fn objects); otherwise it's a plain map used as a fn: (m key dflt) */
        Clove *out;
        if (dispatch_deftype_method(env, fn, "invoke", argv, nargs, &out)) return out;
        /* a reify keeps `invoke` per-instance in :clove/impls (e.g. DataScript's
         * Comparator reify is called as a 2-arg fn) */
        Clove *impls, *inv;
        static Clove *KW_IMPLS;
        if (!KW_IMPLS) KW_IMPLS = mk_kw(intern("clove/impls", 11));
        if (map_find(fn, KW_IMPLS, &impls) &&
            impls != NIL && impls->tag == CLOVE_MAP &&
            map_find(impls, mk_sym(intern("invoke", 6)), &inv)) {
            return apply_with_self(env, inv, fn, argv, nargs, "invoke");
        }
        if (nargs < 1 || nargs > 2) clove_error("map lookup takes 1 or 2 args, got %d", nargs);
        if (map_find(fn, a0, &out)) return out;
        return a1;
    }
    if (fn->tag == CLOVE_SET) {
        if (nargs < 1 || nargs > 2) clove_error("set lookup takes 1 or 2 args, got %d", nargs);
        Clove *out;
        if (set_contains(fn, a0, &out)) return out;
        return a1;
    }
    if (fn->tag == CLOVE_THASH) {
        if (nargs < 1 || nargs > 2) clove_error("transient lookup takes 1 or 2 args, got %d", nargs);
        Clove *gargv[3] = { fn, a0, a1 };
        return prim_get(env, gargv, 3);
    }
    if (fn->tag == CLOVE_SORTED) {
        if (nargs < 1 || nargs > 2) clove_error("collection lookup takes 1 or 2 args, got %d", nargs);
        Clove *out;
        if (sorted_get(env, fn, a0, &out)) return out;
        return a1;
    }
    if (fn->tag == CLOVE_IARRAY) {
        int64_t i;
        if (!int_value(a0, &i) || i < 0 || i >= (int64_t)fn->as.iarr.n)
            clove_error("int-array lookup: bad index");
        return iarr_get(fn, i);
    }
    if (fn->tag == CLOVE_VECTOR || fn->tag == CLOVE_TVEC) {  /* transients too */
        int64_t i;
        if (!int_value(a0, &i)) clove_error("vector lookup needs an integer index");
        if (i < 0 || (size_t)i >= vec_len(fn))
            clove_error_cls("IndexOutOfBoundsException", "index %lld out of bounds for length %zu", (long long)i, vec_len(fn));
        return vec_nth(fn, (size_t)i);
    }
    /* Symbols as functions: ('k m) and ('k m default), like keywords. */
    if (fn->tag == CLOVE_SYMBOL) {
        if (nargs < 1 || nargs > 2) clove_error("symbol lookup takes 1 or 2 args, got %d", nargs);
        Clove *out;
        if (a0 != NIL && a0->tag == CLOVE_MAP && map_find(a0, fn, &out)) return out;
        return a1;
    }
    clove_error("%s is not callable as a function", val_desc(fn));
    return NIL;
}

/* One arity: validate a [params] vector and pair it with its body. */
static Clove *build_arity(Clove *params_vec, Clove *body) {
    if (params_vec == NIL || params_vec->tag != CLOVE_VECTOR)
        clove_error("fn params must be a vector");
    Clove *params = NIL, **t = &params;
    for (size_t i = 0; i < vec_len(params_vec); i++) {
        Clove *p = vec_nth(params_vec, i);
        if (p == NIL) continue;     /* a #?(:cljs ..)-only param elides to nil */
        bool is_amp = p->tag == CLOVE_SYMBOL && p->as.sym == sym_amp();
        if (is_amp && i + 2 != vec_len(params_vec))
            clove_error("fn params: & must be followed by exactly one binding");
        if (!is_amp && p->tag != CLOVE_SYMBOL && p->tag != CLOVE_VECTOR && p->tag != CLOVE_MAP)
            clove_error("fn params: unsupported binding form");
        *t = mk_cons(p, NIL);
        t = &(*t)->as.cons.tail;
    }
    /* {:pre [..] :post [..]} as the first of MULTIPLE body forms: assert each
     * :pre before the body, each :post after with % bound to the return value
     * — (assert p)... (let [% (do body)] (assert q)... %). */
    if (body != NIL && body->tag == CLOVE_LIST && body->as.cons.head != NIL &&
        body->as.cons.head->tag == CLOVE_MAP && body->as.cons.tail != NIL) {
        Clove *pp = body->as.cons.head, *pres = NIL, *posts = NIL;
        map_find(pp, mk_kw(intern("pre", 3)), &pres);
        map_find(pp, mk_kw(intern("post", 4)), &posts);
        if ((pres != NIL && pres->tag == CLOVE_VECTOR) ||
            (posts != NIL && posts->tag == CLOVE_VECTOR)) {
            const char *ASSERT = intern("assert", 6);
            Clove *rest = body->as.cons.tail, *out = NIL, **ot = &out;
            if (pres != NIL && pres->tag == CLOVE_VECTOR)
                for (size_t i = 0; i < vec_len(pres); i++) {
                    *ot = mk_cons(mk_cons(mk_sym(ASSERT), mk_cons(vec_nth(pres, i), NIL)), NIL);
                    ot = &(*ot)->as.cons.tail;
                }
            if (posts != NIL && posts->tag == CLOVE_VECTOR) {
                Clove *pct = mk_sym(intern("%", 1));
                Clove *bv[2] = { pct, mk_cons(mk_sym(intern("do", 2)), rest) };
                Clove *lbody = NIL, **lt = &lbody;
                for (size_t i = 0; i < vec_len(posts); i++) {
                    *lt = mk_cons(mk_cons(mk_sym(ASSERT), mk_cons(vec_nth(posts, i), NIL)), NIL);
                    lt = &(*lt)->as.cons.tail;
                }
                *lt = mk_cons(pct, NIL);   /* the return value */
                *ot = mk_cons(mk_cons(mk_sym(intern("let", 3)),
                                      mk_cons(mk_vector(bv, 2), lbody)), NIL);
            } else {
                *ot = rest;
            }
            body = out;
        }
    }
    return mk_cons(params, body);
}

/* Build an interpreted fn from the forms after `fn` (or after a defn name):
 * single arity ([params] body...) or multi-arity (([p] b...) ([p q] b...)). */
/* The **arities** cache marker on fn source spines (see make_fn). */
static bool is_arities_meta(Clove *m) {
    static const char *SYM_ARITIES;
    if (!SYM_ARITIES) SYM_ARITIES = intern("**arities**", 11);
    return m != NULL && m != NIL && m->tag == CLOVE_LIST &&
           m->as.cons.head->tag == CLOVE_SYMBOL &&
           m->as.cons.head->as.sym == SYM_ARITIES;
}

/* Realize lazy tails hidden in a form's list spine, IN PLACE. Macro-built
 * fn forms routinely carry one — `(cons params (drop 2 m))`, `(list* ..)` —
 * and the clause/body walkers below step raw cons tails, so a lazy tail
 * read as an EMPTY BODY (the fn silently returned nil). Element-preserving,
 * hence invisible to other holders; in place so the **arities** cache marker
 * on the spine survives (a copy would recompile the fn per closure). */
static Clove *realize_spine(Clove *l) {
    if (l == NIL) return NIL;
    if (l->tag != CLOVE_LIST) return to_seq(l);
    Clove *c = l;
    while (c->as.cons.tail != NIL && c->as.cons.tail->tag == CLOVE_LIST) c = c->as.cons.tail;
    if (c->as.cons.tail != NIL) c->as.cons.tail = to_seq(c->as.cons.tail);
    return l;
}

static Clove *make_fn(CloveEnv *env, Clove *forms, bool is_macro) {
    /* The closure holds env — every frame up the chain may now outlive its
     * scope, so loop frames among them must stop rebinding in place
     * (VOP_REBIND). Parents never change, so an already-marked frame means
     * its whole ancestry is marked: stop there. */
    for (CloveEnv *e = env; e && !e->captured; e = e->parent) e->captured = 1;
    /* Arities (and the chunks cached on them) are pure structure: share
     * them across every closure built from the same source forms. A hot
     * loop creating a closure per iteration otherwise RECOMPILES its
     * body each call (5M+ vm_compiles in one profile). */
    if (forms != NIL && forms->tag == CLOVE_LIST &&
        is_arities_meta(forms->meta)) {
        Clove *f = alloc(CLOVE_FN);
        f->as.fn.arities = forms->meta->as.cons.tail;
        f->as.fn.env = env;
        f->as.fn.is_macro = is_macro;
        return f;
    }
    forms = realize_spine(forms);
    Clove *arities = NIL, **t = &arities;
    if (forms != NIL && forms->as.cons.head->tag == CLOVE_VECTOR) {
        *t = mk_cons(build_arity(forms->as.cons.head, forms->as.cons.tail), NIL);
    } else {
        for (Clove *c = forms; c && c->tag == CLOVE_LIST; c = c->as.cons.tail) {
            Clove *clause = realize_spine(c->as.cons.head);
            if (clause == NIL || clause->tag != CLOVE_LIST)
                clove_error("fn: expected ([params] body...) clauses");
            *t = mk_cons(build_arity(clause->as.cons.head, clause->as.cons.tail), NIL);
            t = &(*t)->as.cons.tail;
        }
        if (arities == NIL) clove_error("fn needs at least one arity");
    }
    /* NOTE: cache only engages when the spine carries no other meta —
     * any foreign meta silently reverts to rebuild-per-closure (the 5M-
     * compile cliff); log it so the cliff is visible. */
    if (forms != NIL && forms->tag == CLOVE_LIST) {
        if (forms->meta == NULL)
            forms->meta = mk_cons(mk_sym(intern("**arities**", 11)), arities);
        else if (!is_arities_meta(forms->meta) && getenv("CLOVE_VM_LOG"))
            fprintf(stderr, "[vm] arities cache bypassed (foreign meta)\n");
    }
    Clove *f = alloc(CLOVE_FN);
    f->as.fn.arities = arities;
    f->as.fn.env = env;
    f->as.fn.is_macro = is_macro;
    return f;
}

static Clove *prim_with_meta(CloveEnv *env, Clove **argv, int nargs);
static Clove *with_meta_of(Clove *v, Clove *m) {
    if (!m) return v;
    Clove *argv[2] = { v, m };
    return prim_with_meta(NULL, argv, 2);
}

/* :line/:col/:file, which the reader puts on every list read from a file */
static bool meta_loc_key(Clove *k) {
    static const char *L, *C, *F;
    if (!L) { L = intern("line", 4); C = intern("col", 3); F = intern("file", 4); }
    return k != NIL && k->tag == CLOVE_KEYWORD && (k->as.kw == L || k->as.kw == C || k->as.kw == F);
}

/* Does the form carry metadata beyond reader locations? Allocation-free: it
 * runs on every tree-walked fn form. */
static bool form_has_user_meta(Clove *form) {
    Clove *m = form->meta;
    if (!m || m->tag != CLOVE_MAP) return false;
    static Clove *L, *C, *F;
    if (!L) { L = mk_kw(intern("line", 4)); C = mk_kw(intern("col", 3)); F = mk_kw(intern("file", 4)); }
    size_t loc = 0;
    if (form->tag == CLOVE_LIST)
        loc = (size_t)map_find(m, L, NULL) + map_find(m, C, NULL) + map_find(m, F, NULL);
    return m->as.map.count > loc;
}

/* The reader's metadata on a collection literal or fn form, evaluated as
 * Clojure does: keys and values are expressions, except that a symbol :tag
 * stays a symbol (a type hint names a class clove may not have). Location
 * keys are dropped. NULL when nothing is left. */
static Clove *eval_form_meta(CloveEnv *env, Clove *form) {
    if (!form->meta || form->meta->tag != CLOVE_MAP) return NULL;
    Clove *kw_tag = mk_kw(intern("tag", 3));
    Clove *m = NULL;
    for (Clove *e = map_entry_list(form->meta); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
        Clove *kf = e->as.cons.head->as.cons.head, *vf = e->as.cons.head->as.cons.tail;
        if (meta_loc_key(kf)) continue;
        Clove *k = eval(env, kf);
        Clove *v = k == kw_tag && vf != NIL && vf->tag == CLOVE_SYMBOL ? vf : eval(env, vf);
        m = map_assoc(m ? m : mk_map(), k, v);
    }
    return m;
}

/* Syntax-quote, as Clojure's reader does it but at eval time: copy the
 * template, evaluating ~x holes and splicing ~@xs. Symbols resolve the way
 * the JVM resolves them (qq_symbol); x# names a gensym shared by one
 * syntax-quote (*gs, a map from x# to its gensym). A nested `form is first
 * rewritten into the seq/concat/list code the JVM reader would produce
 * (qq_code), and that code is then the outer template. */
static int gensym_counter;
static const char **core_key;   /* root names defined by the prelude (core_seal) */
static size_t core_cap;
static void core_seal(void) {
    free(core_key);
    core_key = malloc(ridx_cap * sizeof *core_key);
    if (!core_key) { fputs("out of memory\n", stderr); exit(1); }
    memcpy(core_key, ridx_key, ridx_cap * sizeof *core_key);
    core_cap = ridx_cap;
}
static Clove *mk_var_cell(Binding *b);
static bool core_name(const char *name) {
    if (!core_cap) return false;
    for (size_t j = ridx_slot(name, core_cap); core_key[j]; j = (j + 1) & (core_cap - 1))
        if (core_key[j] == name) return true;
    return false;
}
static bool name_in(const char *s, const char *const *names) {
    for (; *names; names++) if (!strcmp(s, *names)) return true;
    return false;
}
static Clove *qq_symbol(CloveEnv *env, Clove *form, Clove **gs) {
    static const char *const jvm_special[] = {
        "def", "loop*", "recur", "if", "case*", "let*", "letfn*", "do", "fn*",
        "quote", "var", "import*", ".", "set!", "deftype*", "reify*", "try",
        "throw", "monitor-enter", "monitor-exit", "catch", "finally", "new",
        "&", NULL};
    /* clove's own special forms that are clojure.core macros on the JVM */
    static const char *const core_special[] = {
        "and", "or", "when", "cond", "let", "fn", "loop", "defn", "defmacro",
        "binding", "with-redefs", "lazy-seq", "ns", "require", "use", "import",
        NULL};
    const char *name = form->as.symc.name;
    const char *home = form->as.symc.home_ns;
    /* prelude templates stay bare and keep x# literal: clove's core macros
     * rely on both (one x# shared across separate templates) */
    if (!home) return form;
    size_t n = strlen(name);
    if (n > 1 && name[n - 1] == '#' && !strchr(name, '/')) {
        Clove *g;
        if (*gs && map_find(*gs, form, &g)) return g;
        SBuf sb = {0};
        sb_printf(&sb, "%.*s__%d__auto__", (int)(n - 1), name, gensym_counter++);
        g = mk_sym(intern(sb.data, sb.len));
        free(sb.data);
        *gs = map_assoc(*gs ? *gs : mk_map(), form, g);
        return g;
    }
    const char *slash = strchr(name, '/');
    if (slash && slash != name && slash[1]) {
        /* `r.syntax/x under (:require [meander.syntax.epsilon :as r.syntax]) */
        size_t plen = (size_t)(slash - name);
        const char *pre = intern(name, plen), *full = NULL;
        /* user aliases only: the prelude's own (clojure.string -> str) are
         * clove internals, and `clojure.string/join must stay as written */
        for (int i = 0; i < n_aliases && !full; i++)
            if (alias_table[i] == pre && alias_owner[i] == home) full = alias_ns[i];
        for (int i = 0; i < n_aliases && !full; i++)
            if (alias_table[i] == pre && alias_owner[i]) full = alias_ns[i];
        if (full && strncmp(full, name, plen) != 0)
            return mk_sym(intern_qual(full, slash + 1));
        /* re-homed to the expansion's ns, like every symbol qualified here:
         * a nested macro call then expands under the caller's *ns* */
        return home == cur_reader_ns ? form : mk_sym(name);
    }
    if (slash || name[0] == '.' || name[n - 1] == '.' || strchr(name, '.') ||
        name_in(name, jvm_special))
        return form;
    CloveEnv *root = env_root(env);
    const char *qual = intern_qual(home, name);
    if (root_binding(root, qual)) return mk_sym(qual);
    for (int i = 0; i < n_refers; i++)
        if (refer_from[i] == qual) return mk_sym(refer_to[i]);
    if (name_in(name, core_special)) return mk_sym(intern_qual("clojure.core", name));
    if (root_binding(root, name)) {
        if (core_name(name)) return mk_sym(intern_qual("clojure.core", name));
        return strcmp(home, "user") ? form : mk_sym(qual);
    }
    /* shortcut: an unresolved Capitalized name is taken for a Java class and
     * left bare (the JVM would write java.lang.String); qualify it if a
     * library ever compares those */
    if (name[0] >= 'A' && name[0] <= 'Z') return form;
    return mk_sym(qual);
}

static Clove *qq_expand_1(CloveEnv *env, Clove *form, Clove **gs);
static Clove *qq_expand(CloveEnv *env, Clove *form, Clove **gs) {
    Clove *r = qq_expand_1(env, form, gs);
    /* metadata rides along, itself syntax-quoted, as in Clojure; an
     * unquoted form's own metadata is dropped */
    if (form == NULL || form == NIL || !form_has_user_meta(form)) return r;
    if (form->tag == CLOVE_LIST && form->as.cons.head->tag == CLOVE_SYMBOL &&
        form->as.cons.head->as.sym == intern("clojure.core/unquote", 20))
        return r;
    Clove *m = mk_map();
    for (Clove *e = map_entry_list(form->meta); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
        if (!meta_loc_key(e->as.cons.head->as.cons.head))
            m = map_assoc(m, e->as.cons.head->as.cons.head, e->as.cons.head->as.cons.tail);
    return with_meta_of(r, qq_expand_1(env, m, gs));
}

static Clove *core_sym(const char *name) { return mk_sym(intern_qual("clojure.core", name)); }
static Clove *list2(Clove *a, Clove *b) { return mk_cons(a, mk_cons(b, NIL)); }
static bool is_unquote(Clove *f, const char *which) {
    return f != NIL && f->tag == CLOVE_LIST && f->as.cons.head->tag == CLOVE_SYMBOL &&
           f->as.cons.head->as.sym == which;
}
/* The code the JVM reader writes for `form: (seq (concat (list 'a) [x] xs)),
 * (apply vector ...), (quote sym). Used for a syntax-quote nested in another. */
static Clove *qq_code(CloveEnv *env, Clove *form, Clove **gs) {
    const char *UQ = intern("clojure.core/unquote", 20);
    const char *UQS = intern("clojure.core/unquote-splicing", 29);
    if (form == NULL || form == NIL) return NIL;
    if (form->tag == CLOVE_SYMBOL)
        return list2(mk_sym(intern("quote", 5)), qq_symbol(env, form, gs));
    if (form->tag == CLOVE_LIST && form->as.cons.head->tag == CLOVE_SYMBOL &&
        form->as.cons.head->as.sym == intern("quasiquote", 10)) {
        Clove *inner_gs = NULL;
        return qq_code(env, qq_code(env, form->as.cons.tail->as.cons.head, &inner_gs), gs);
    }
    if (is_unquote(form, UQ)) return form->as.cons.tail->as.cons.head;
    if (is_unquote(form, UQS)) clove_error("splice not in list");
    if (form->tag == CLOVE_EMPTY) return mk_cons(core_sym("list"), NIL);
    Clove *items;
    if (form->tag == CLOVE_LIST) items = form;
    else if (form->tag == CLOVE_VECTOR || form->tag == CLOVE_SET) items = to_seq(form);
    else if (form->tag == CLOVE_MAP) {
        items = NIL;
        for (Clove *e = map_entry_list(form); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
            items = mk_cons(e->as.cons.head->as.cons.head, mk_cons(e->as.cons.head->as.cons.tail, items));
    } else return form;
    Clove *parts = NIL, **t = &parts;
    for (Clove *l = items; l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
        Clove *el = l->as.cons.head;
        Clove *p = is_unquote(el, UQS) ? el->as.cons.tail->as.cons.head
                 : list2(core_sym("list"), is_unquote(el, UQ) ? el->as.cons.tail->as.cons.head
                                                              : qq_code(env, el, gs));
        *t = mk_cons(p, NIL);
        t = &(*t)->as.cons.tail;
    }
    Clove *seq = list2(core_sym("seq"), mk_cons(core_sym("concat"), parts));
    if (form->tag == CLOVE_LIST) return seq;
    const char *ctor = form->tag == CLOVE_VECTOR ? "vector" : form->tag == CLOVE_SET ? "hash-set" : "hash-map";
    return mk_cons(core_sym("apply"), list2(core_sym(ctor), seq));
}

static Clove *qq_expand_1(CloveEnv *env, Clove *form, Clove **gs) {
    static const char *SYM_UQ, *SYM_UQS;
    if (!SYM_UQ) { SYM_UQ = intern("clojure.core/unquote", 20); SYM_UQS = intern("clojure.core/unquote-splicing", 29); }

    if (form == NULL || form == NIL) return NIL;

    if (form->tag == CLOVE_LIST) {
        Clove *head = form->as.cons.head;
        if (head->tag == CLOVE_SYMBOL && head->as.sym == SYM_UQ)
            return eval(env, form->as.cons.tail->as.cons.head);
        if (head->tag == CLOVE_SYMBOL && head->as.sym == intern("quasiquote", 10)) {
            Clove *inner_gs = NULL;
            return qq_expand_1(env, qq_code(env, form->as.cons.tail->as.cons.head, &inner_gs), gs);
        }
        Clove *out = NIL, **t = &out;
        for (Clove *l = form; l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
            Clove *el = l->as.cons.head;
            if (el != NIL && el->tag == CLOVE_LIST && el->as.cons.head->tag == CLOVE_SYMBOL
                && el->as.cons.head->as.sym == SYM_UQS) {
                /* to_seq so ~@ splices vectors and maps too, not just lists. */
                Clove *spliced = to_seq(eval(env, el->as.cons.tail->as.cons.head));
                for (Clove *s = spliced; s && s->tag == CLOVE_LIST; s = s->as.cons.tail) {
                    *t = mk_cons(s->as.cons.head, NIL);
                    t = &(*t)->as.cons.tail;
                }
            } else {
                *t = mk_cons(qq_expand(env, el, gs), NIL);
                t = &(*t)->as.cons.tail;
            }
        }
        return out;
    }
    if (form->tag == CLOVE_VECTOR) {
        /* Expand into a list first so ~@ splices work inside vector
         * templates ([~@(...)]), then convert. The list is stack-rooted. */
        Clove *out = NIL, **t = &out;
        for (size_t i = 0; i < vec_len(form); i++) {
            Clove *el = vec_nth(form, i);
            if (el != NIL && el->tag == CLOVE_LIST && el->as.cons.head->tag == CLOVE_SYMBOL
                && el->as.cons.head->as.sym == SYM_UQS) {
                Clove *spliced = to_seq(eval(env, el->as.cons.tail->as.cons.head));
                for (Clove *s = spliced; s && s->tag == CLOVE_LIST; s = s->as.cons.tail) {
                    *t = mk_cons(s->as.cons.head, NIL);
                    t = &(*t)->as.cons.tail;
                }
            } else {
                *t = mk_cons(qq_expand(env, el, gs), NIL);
                t = &(*t)->as.cons.tail;
            }
        }
        Clove *v = mk_empty_vec();
        for (Clove *l = out; l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
            v = vec_conj1(v, l->as.cons.head);
        return v;
    }
    if (form->tag == CLOVE_MAP) {
        Clove *m = mk_map();
        for (Clove *e = map_entry_list(form); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            Clove *k = qq_expand(env, e->as.cons.head->as.cons.head, gs);
            Clove *val = qq_expand(env, e->as.cons.head->as.cons.tail, gs);
            m = map_assoc(m, k, val);
        }
        return m;
    }
    if (form->tag == CLOVE_SET) {
        Clove *s = mk_set();
        for (Clove *e = set_element_list(form); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
            s = set_conj(s, qq_expand(env, e->as.cons.head, gs));
        return s;
    }
    if (form->tag == CLOVE_SYMBOL) return qq_symbol(env, form, gs);
    /* Atoms are template literals. */
    return form;
}

/* ── Exception classes ──
 * Exceptions are plain values (an ex-info is a map, an interpreter error a
 * string), so a JVM class rides in METADATA: {:type :IllegalArgumentException}.
 * `type`/`class` already honor :type, and equality/hash ignore metadata.
 *   - (ex-info ...)                     → :ExceptionInfo
 *   - (IllegalStateException. "..") etc → that class
 *   - clove_error_cls sites              → their class, attached when caught
 *   - plain clove_error, (throw 42)      → none: UNTYPED
 * (catch C e ...) picks the first clause whose class the exception is-a,
 * walking the table below. An UNTYPED exception takes any clause except the
 * ones it certainly is not (ExceptionInfo, AssertionError, Error): most
 * interpreter errors do not know their JVM class, and
 * (try (parse s) (catch SomeSpecificException _ dflt)) must keep working. */
static const char *const exc_parents[][2] = {
    {"Exception", "Throwable"}, {"Error", "Throwable"},
    {"RuntimeException", "Exception"},
    {"IllegalArgumentException", "RuntimeException"},
    {"NumberFormatException", "IllegalArgumentException"},
    {"ArityException", "IllegalArgumentException"},
    {"IllegalStateException", "RuntimeException"},
    {"ArithmeticException", "RuntimeException"},
    {"UnsupportedOperationException", "RuntimeException"},
    {"IndexOutOfBoundsException", "RuntimeException"},
    {"ArrayIndexOutOfBoundsException", "IndexOutOfBoundsException"},
    {"StringIndexOutOfBoundsException", "IndexOutOfBoundsException"},
    {"ClassCastException", "RuntimeException"},
    {"NullPointerException", "RuntimeException"},
    {"NoSuchElementException", "RuntimeException"},
    {"ConcurrentModificationException", "RuntimeException"},
    {"UncheckedIOException", "RuntimeException"},
    {"ExceptionInfo", "RuntimeException"},
    {"IOException", "Exception"},
    {"FileNotFoundException", "IOException"}, {"EOFException", "IOException"},
    {"UnknownHostException", "IOException"}, {"SocketException", "IOException"},
    {"ConnectException", "SocketException"},
    {"InterruptedException", "Exception"}, {"TimeoutException", "Exception"},
    {"ExecutionException", "Exception"}, {"ClassNotFoundException", "Exception"},
    {"AssertionError", "Error"}, {"VirtualMachineError", "Error"},
    {"StackOverflowError", "VirtualMachineError"},
    {"OutOfMemoryError", "VirtualMachineError"},
};

/* java.lang.Exception → Exception: classes match by simple name */
static const char *class_simple(const char *n) {
    const char *d = strrchr(n, '.');
    return (d && d[1]) ? d + 1 : n;
}

static const char *exc_parent(const char *c) {
    if (!strcmp(c, "Throwable")) return NULL;
    for (size_t i = 0; i < sizeof exc_parents / sizeof exc_parents[0]; i++)
        if (!strcmp(exc_parents[i][0], c)) return exc_parents[i][1];
    return "Exception";   /* a class the table has never heard of */
}

static bool exc_isa(const char *cls, const char *target) {
    if (!strcmp(target, "Object")) return true;
    if (!strcmp(target, "IExceptionInfo")) target = "ExceptionInfo";
    for (int guard = 0; cls && guard < 16; guard++, cls = exc_parent(cls))
        if (!strcmp(cls, target)) return true;
    return false;
}

/* The class recorded on an exception value, or NULL when untyped. */
static const char *exc_class_of(Clove *v) {
    Clove *t;
    if (v == NULL || v == NIL || v->meta == NULL || v->meta->tag != CLOVE_MAP) return NULL;
    if (!map_find(v->meta, mk_kw(intern("type", 4)), &t) || t == NIL) return NULL;
    if (t->tag == CLOVE_KEYWORD) return class_simple(t->as.kw);
    if (t->tag == CLOVE_SYMBOL) return class_simple(t->as.sym);
    return NULL;
}

static Clove *exc_with_class(Clove *v, const char *cls) {
    Clove *m = map_assoc(mk_map(), mk_kw(intern("type", 4)), mk_kw(intern(cls, strlen(cls))));
    v->meta = m;
    return v;
}

/* The exception in flight as a value: what (catch _ e) binds. A message-style
 * error becomes its message string, carrying err_class when it has one. */
static Clove *err_as_value(void) {
    if (cur_exc) return cur_exc;
    Clove *sv = mk_str(err_msg, strlen(err_msg));
    return err_class ? exc_with_class(sv, err_class) : sv;
}

static bool catch_matches(const char *catch_class, Clove *exc) {
    const char *c = class_simple(catch_class);
    if (!strcmp(c, "Throwable") || !strcmp(c, "Object")) return true;
    const char *ec = exc_class_of(exc);
    if (!ec)
        return strcmp(c, "ExceptionInfo") && strcmp(c, "IExceptionInfo") &&
               strcmp(c, "AssertionError") && strcmp(c, "Error");
    return exc_isa(ec, c);
}

static Clove *eval_inner(CloveEnv *env, Clove *form);

/* eval wrapper: maintains the form stack that error traces snapshot.
 * longjmp unwinds restore eval_sp from ErrFrames / top-level handlers. */
static Clove *eval(CloveEnv *env, Clove *form) {
    if (g_interrupt) { g_interrupt = 0; clove_error("interrupted"); }
    if (form == NULL || form == NIL) return NIL;
    if (form->tag != CLOVE_LIST) return eval_inner(env, form);
    char probe;
    stack_note(&probe);
    if (eval_sp < EVAL_STACK_MAX) {
        eval_stack[eval_sp++] = form;
        Clove *r = eval_inner(env, form);
        eval_sp--;
        return r;
    }
    return eval_inner(env, form);
}

/* The special forms below run out of line: their locals (arg buffers,
 * error frames, binding arrays) would otherwise sit in every eval_inner
 * frame, costing stack depth and leaving stale words that pin dead data
 * for the conservative scan. */
static __attribute__((noinline)) Clove *eval_try(CloveEnv *env, Clove *rest) {
    static const char *SYM_CATCH, *SYM_FINALLY;
    if (!SYM_CATCH) { SYM_CATCH = intern("catch", 5); SYM_FINALLY = intern("finally", 7); }
    /* (try body... (catch ExClass e handler...)... (finally fin...))
     * The first catch clause whose class matches handles the
     * exception (catch_matches; see "Exception classes"); none
     * matching rethrows it. finally runs on every exit: normal,
     * body throw, handler throw, or no clause matching. */
    Clove *body = NIL, **bt = &body;
    Clove *catch_clause = NULL, *finally_clause = NULL;
    for (Clove *c = rest; c && c->tag == CLOVE_LIST; c = c->as.cons.tail) {
        Clove *f = c->as.cons.head;
        const char *fh = (f != NIL && f->tag == CLOVE_LIST &&
                          f->as.cons.head->tag == CLOVE_SYMBOL)
                         ? f->as.cons.head->as.sym : NULL;
        if (fh == SYM_CATCH) {
            if (finally_clause) clove_error("try: catch must precede finally");
            need_args(f->as.cons.tail, 2, "catch");
            sym_name(f->as.cons.tail->as.cons.head, "catch class");
            sym_name(f->as.cons.tail->as.cons.tail->as.cons.head,
                     "catch binding");
            if (!catch_clause) catch_clause = f;
        } else if (fh == SYM_FINALLY) {
            if (finally_clause) clove_error("try: only one finally clause is allowed");
            finally_clause = f;
        } else {
            if (catch_clause || finally_clause)
                clove_error("try: body form after catch/finally");
            *bt = mk_cons(f, NIL);
            bt = &(*bt)->as.cons.tail;
        }
    }

    /* volatile: read after a longjmp back into this frame. */
    Clove * volatile body_v = body;
    Clove * volatile catch_v = catch_clause;   /* first catch, or NULL */
    Clove * volatile clauses_v = rest;
    Clove * volatile finally_v = finally_clause;
    Clove * volatile result = NIL;
    volatile bool pending = false;  /* unhandled exception to rethrow */

    ErrFrame frame;
    frame.prev = err_top;
    frame.vsp_save = vsp;
    frame.esp_save = eval_sp;
    frame.vm_tsp_save = vm_tsp; frame.ns_save = cur_reader_ns; frame.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL;
    frame.rd_line_save = rd_line;
    frame.rd_start_save = rd_line_start;
    frame.rd_file_save = rd_file_cell;
    err_top = &frame;
    if (setjmp(frame.jb) == 0) {
        result = eval_body(env, body_v);
        err_top = frame.prev;
    } else {
        err_top = frame.prev;
        vsp = frame.vsp_save;
        eval_sp = frame.esp_save;
        vm_tsp = frame.vm_tsp_save; cur_reader_ns = frame.ns_save; if (g_ns_binding && frame.nsvar_save) g_ns_binding->value = frame.nsvar_save;
        rd_line = frame.rd_line_save;
        rd_line_start = frame.rd_start_save;
        rd_file_cell = frame.rd_file_save;
        /* first clause whose class the exception is-a */
        Clove *exc = NULL, *hit = NULL;
        if (catch_v) {
            exc = err_as_value();
            for (Clove *c = clauses_v; c && c->tag == CLOVE_LIST; c = c->as.cons.tail) {
                Clove *f = c->as.cons.head;
                if (f != NIL && f->tag == CLOVE_LIST &&
                    f->as.cons.head->tag == CLOVE_SYMBOL &&
                    f->as.cons.head->as.sym == SYM_CATCH &&
                    catch_matches(f->as.cons.tail->as.cons.head->as.sym, exc)) {
                    hit = f;
                    break;
                }
            }
        }
        if (hit) {
            /* Bind the exception value; run the handler under
             * its own frame so finally still runs if it throws. */
            cur_exc = NULL;
            CloveEnv *scope = env_new(env);
            Clove *cc = hit->as.cons.tail;           /* (Class e body...) */
            env_define(scope, cc->as.cons.tail->as.cons.head->as.sym, exc);
            ErrFrame hframe;
            hframe.prev = err_top;
            hframe.vsp_save = vsp;
            hframe.esp_save = eval_sp;
            hframe.vm_tsp_save = vm_tsp; hframe.ns_save = cur_reader_ns; hframe.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL;
            hframe.rd_line_save = rd_line;
            hframe.rd_start_save = rd_line_start;
            hframe.rd_file_save = rd_file_cell;
            err_top = &hframe;
            if (setjmp(hframe.jb) == 0) {
                result = eval_body(scope, cc->as.cons.tail->as.cons.tail);
                err_top = hframe.prev;
            } else {
                err_top = hframe.prev;
                vsp = hframe.vsp_save;
                eval_sp = hframe.esp_save;
                vm_tsp = hframe.vm_tsp_save; cur_reader_ns = hframe.ns_save; if (g_ns_binding && hframe.nsvar_save) g_ns_binding->value = hframe.nsvar_save;
                rd_line = hframe.rd_line_save;
                rd_line_start = hframe.rd_start_save;
                rd_file_cell = hframe.rd_file_save;
                pending = true;     /* handler threw */
            }
        } else {
            pending = true;   /* no clause took it: rethrow after finally */
        }
    }
    if (finally_v) {  /* a throwing finally replaces any pending exception */
        /* The pending exception lives in globals (cur_exc, or
         * err_msg + err_class), and the finally body is free to
         * throw and catch errors of its own -- park it across. */
        Clove *pend_exc = NULL, *pend_val = NULL;
        const char *pend_cls = NULL;
        if (pending) {
            pend_exc = cur_exc;
            pend_val = err_as_value();
            pend_cls = err_class;
        }
        eval_body(env, finally_v->as.cons.tail);
        if (pending) {
            cur_exc = pend_exc;
            err_class = pend_cls;
            if (!pend_exc)
                err_msg_set("%s", pend_val->as.str);
        }
    }
    if (pending) clove_raise();
    return result;
}

static __attribute__((noinline)) Clove *eval_ns(CloveEnv *env, Clove *rest) {
    /* (ns name (:require [a.b :as x] ...)) — load the
     * :require clauses; everything else is tolerated. */
    static const char *KW_REQ, *KW_IMPORT, *KW_USE;
    if (!KW_REQ) { KW_REQ = intern("require", 7);
                   KW_IMPORT = intern("import", 6);
                   KW_USE = intern("use", 3); }
    /* Enter the namespace FIRST: the clauses' :as/:refer
     * registrations key their owner off cur_reader_ns, so
     * processing them before entering attributed them to
     * the PREVIOUS ns (invisible when require-one had
     * already entered it around load-file; wrong for a
     * top-level script's own ns form). Subsequent reads
     * stamp home_ns and defs land under name/ as before
     * (run_stream alternates read/eval, so the rest of
     * the file is read with the ns active). */
    {
        Clove *nsn = rest != NIL && rest->tag == CLOVE_LIST
                    ? rest->as.cons.head : NIL;
        if (nsn != NIL && nsn->tag == CLOVE_SYMBOL)
            set_cur_ns(env_root(env), nsn->as.symc.name);
    }
    for (Clove *c = rest; c && c->tag == CLOVE_LIST; c = c->as.cons.tail) {
        Clove *cl = c->as.cons.head;
        /* clause head keyword -> which per-spec handler */
        const char *kw = NULL;
        if (cl != NIL && cl->tag == CLOVE_LIST &&
            cl->as.cons.head->tag == CLOVE_KEYWORD)
            kw = cl->as.cons.head->as.kw;
        else if (cl != NIL && cl->tag == CLOVE_VECTOR && vec_len(cl) > 0 &&
                 vec_nth(cl, 0)->tag == CLOVE_KEYWORD)
            kw = vec_nth(cl, 0)->as.kw;
        const char *callee_name =
            kw == KW_REQ    ? "clove/require-one" :
            kw == KW_USE    ? "clove/use-one"     :
            kw == KW_IMPORT ? "clove/import-one"  : NULL;
        if (!callee_name) continue;
        Clove *callee = env_lookup_maybe(env, callee_name);
        if (!callee) continue;
        if (cl->tag == CLOVE_LIST) {
            for (Clove *sp = cl->as.cons.tail; sp && sp->tag == CLOVE_LIST;
                 sp = sp->as.cons.tail) {
                Clove *one[1] = {sp->as.cons.head};
                apply(env, callee, one, 1);
            }
        } else {
            for (uint32_t vi = 1; vi < vec_len(cl); vi++) {
                Clove *one[1] = {vec_nth(cl, vi)};
                apply(env, callee, one, 1);
            }
        }
    }
    return NIL;
}

static __attribute__((noinline)) Clove *eval_binding(CloveEnv *env, bool is_binding, Clove *rest) {
    /* (binding [*v* val ...] body) pushes a DynFrame (see
     * dyn_run). with-redefs mutates the roots in place,
     * restored on every exit path via a handler frame. */
    Clove *bv = rest->as.cons.head;
    if (bv == NIL || bv->tag != CLOVE_VECTOR || vec_len(bv) % 2 != 0)
        clove_error("binding needs an even-sized vector");
    size_t n = vec_len(bv) / 2;
    if (n > 16) clove_error("binding: too many vars");
    Binding *slots[16];
    Clove *saved[16];
    CloveEnv *root = env_root(env);
    for (size_t i = 0; i < n; i++) {
        Clove *symc = vec_nth(bv, i * 2);
        const char *nm = sym_name(symc, "binding");
        Binding *b = NULL;
        /* home-ns first, like symbol resolution: a
         * (def ^:dynamic *v*) inside (ns foo) lands
         * under foo/, and binding must find it there */
        if (symc->as.symc.home_ns && !strchr(nm, '/')) {
            const char *qual = intern_qual(symc->as.symc.home_ns, nm);
            b = root_binding(root, qual);
            /* binding a referred var rebinds the shared
             * source global, so other ns's reads see it */
            if (!b)
                for (int ri = 0; ri < n_refers; ri++)
                    if (refer_from[ri] == qual) {
                        b = root_binding(root, refer_to[ri]);
                        if (b) break;
                    }
        }
        if (!b)
            b = root_binding(root, nm);
        /* aliased dynamic var like cfg/-star-v-star-: resolve
         * the alias to its full ns, else the bare var name */
        if (!b) {
            const char *slash = strchr(nm, '/');
            if (slash && slash != nm) {
                const char *pre = intern(nm, (size_t)(slash - nm));
                const char *base = slash + 1;
                const char *full = alias_lookup(pre, symc->as.symc.home_ns);
                if (full) {
                    const char *q = intern_qual(full, base);
                    b = root_binding(root, q);
                }
                if (!b) {
                    const char *bb = intern(base, strlen(base));
                    b = root_binding(root, bb);
                }
            }
        }
        if (!b) clove_error("binding: unable to resolve %s", nm);
        slots[i] = b;
    }
    /* parallel semantics, like Clojure: evaluate every
     * init before mutating any var — a throw mid-inits
     * then unwinds with nothing to restore */
    Clove *newv[16];
    for (size_t i = 0; i < n; i++)
        newv[i] = eval(env, vec_nth(bv, i * 2 + 1));
    if (is_binding) {
        DynFrame fr = { NULL, (int)n, slots, newv, NULL };
        return dyn_run(env, &fr, rest->as.cons.tail, NULL, NULL, 0);
    }
    for (size_t i = 0; i < n; i++) {
        saved[i] = slots[i]->value;
        slots[i]->value = newv[i];
    }
    ErrFrame frame;
    frame.prev = err_top;
    frame.vsp_save = vsp;
    frame.esp_save = eval_sp;
    frame.vm_tsp_save = vm_tsp; frame.ns_save = cur_reader_ns; frame.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL;
    frame.rd_line_save = rd_line;
    frame.rd_start_save = rd_line_start;
    frame.rd_file_save = rd_file_cell;
    err_top = &frame;
    Clove * volatile result = NIL;
    volatile bool threw = false;
    if (setjmp(frame.jb) == 0) {
        result = eval_body(env, rest->as.cons.tail);
        err_top = frame.prev;
    } else {
        err_top = frame.prev;
        vsp = frame.vsp_save;
        eval_sp = frame.esp_save;
        vm_tsp = frame.vm_tsp_save; cur_reader_ns = frame.ns_save; if (g_ns_binding && frame.nsvar_save) g_ns_binding->value = frame.nsvar_save;
        rd_line = frame.rd_line_save;
        rd_line_start = frame.rd_start_save;
        rd_file_cell = frame.rd_file_save;
        threw = true;
    }
    for (size_t i = 0; i < n; i++) slots[i]->value = saved[i];
    if (threw) clove_raise();
    return result;
}

static __attribute__((noinline)) Clove *eval_defmacro(CloveEnv *env, Clove *rest) {
    /* (defmacro name [params] body...) — a fn flagged so that
     * eval calls it on unevaluated forms and re-evals the result. */
    need_args(rest, 2, "defmacro");
    bool mac_private = false;
    Clove *mac_doc = NIL;
    Clove *mac_name = rest->as.cons.head;
    const char *name = sym_name(mac_name, "defmacro");
    if (mac_name->meta && mac_name->meta->tag == CLOVE_MAP) {
        Clove *pv;      /* ^:private / ^{:doc ".."} written as literals */
        mac_private = map_find(mac_name->meta, mk_kw(intern("private", 7)), &pv) && is_truthy(pv);
        if (map_find(mac_name->meta, mk_kw(intern("doc", 3)), &pv) && pv != NIL && pv->tag == CLOVE_STRING)
            mac_doc = pv;
    }
    Clove *mbody = rest->as.cons.tail;
    if (mbody->as.cons.head->tag == CLOVE_STRING &&
        mbody->as.cons.tail != NIL) {
        mac_doc = mbody->as.cons.head;   /* docstring → doc registry */
        mbody = mbody->as.cons.tail;
    }
    if (mbody->as.cons.head->tag == CLOVE_MAP &&
        mbody->as.cons.tail != NIL) {
        Clove *dv;                        /* attr-map may carry :doc */
        if (mac_doc == NIL &&
            map_find(mbody->as.cons.head, mk_kw(intern("doc", 3)), &dv) &&
            dv != NIL && dv->tag == CLOVE_STRING)
            mac_doc = dv;
        mbody = mbody->as.cons.tail;
    }
    Clove *m = make_fn(env, mbody, true);
    {
        const char *st = env_define_root(env_root(env), name, m);
        if (strchr(st, '/')) mark_private_def(st, mac_private);
        if (mac_doc != NIL) doc_put(st, mac_doc->as.str, NULL);
        return mk_var_cell(root_binding(env_root(env), st));
    }
}

static __attribute__((noinline)) Clove *eval_defn(CloveEnv *env, Clove *rest) {
    const char *SYM_FN = intern("fn", 2), *SYM_DEF = intern("def", 3);
    /* (defn name [params] body...) ≡ (def name (fn [params] body...));
     * a docstring rides along in the def rewrite so the DEF
     * branch records it in the doc registry. */
    need_args(rest, 2, "defn");
    Clove *name = rest->as.cons.head;
    Clove *fbody = rest->as.cons.tail;
    Clove *fdoc = NIL;
    if (fbody->as.cons.head->tag == CLOVE_STRING &&
        fbody->as.cons.tail != NIL) {
        fdoc = fbody->as.cons.head;
        fbody = fbody->as.cons.tail;
    }
    if (fbody->as.cons.head->tag == CLOVE_MAP &&
        fbody->as.cons.tail != NIL) {
        Clove *dv;                     /* attr-map may carry :doc */
        if (fdoc == NIL &&
            map_find(fbody->as.cons.head, mk_kw(intern("doc", 3)), &dv) &&
            dv != NIL && dv->tag == CLOVE_STRING)
            fdoc = dv;
        /* the rest of it is var metadata, merged over the name's */
        if (name != NIL && name->tag == CLOVE_SYMBOL) {
            Clove *nm = name->meta && name->meta->tag == CLOVE_MAP ? name->meta : mk_map();
            for (Clove *e = map_entry_list(fbody->as.cons.head); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
                nm = map_assoc(nm, e->as.cons.head->as.cons.head, e->as.cons.head->as.cons.tail);
            Clove *ns = alloc(CLOVE_SYMBOL);
            ns->as = name->as;
            ns->meta = nm;
            name = ns;
        }
        fbody = fbody->as.cons.tail;
    }
    Clove *fn_form = mk_cons(mk_sym(SYM_FN), fbody);
    Clove *fn_tail = mk_cons(fn_form, NIL);
    Clove *def_form = mk_cons(mk_sym(SYM_DEF),
                       mk_cons(name, fdoc == NIL ? fn_tail
                                     : mk_cons(fdoc, fn_tail)));
    return eval(env, def_form);
}

static __attribute__((noinline)) Clove *eval_def(CloveEnv *env, Clove *rest) {
    need_args(rest, 1, "def");
    Clove *namef = rest->as.cons.head;
    /* a #?(:cljs ..)-only def name elides to nil here — skip it */
    if (namef == NIL) return NIL;
    const char *name = sym_name(namef, "def");
    /* The name's metadata is evaluated, as Clojure's def does, so
     * ^{:test (fn [] ..)} stores a fn. :private also goes to the
     * private-defs table, :doc to the doc registry. */
    Clove *dm = eval_form_meta(env, namef);
    bool def_private = false;
    Clove *def_doc = NIL;
    if (dm) {
        Clove *pv;
        def_private = map_find(dm, mk_kw(intern("private", 7)), &pv) && is_truthy(pv);
        if (map_find(dm, mk_kw(intern("doc", 3)), &pv) && pv != NIL && pv->tag == CLOVE_STRING)
            def_doc = pv;
    } else dm = NIL;
    Clove *valf = rest->as.cons.tail;
    /* (def name): no value — an unbound-var declaration => nil */
    if (valf == NIL) {
        const char *st = env_define_root(env_root(env), name, NIL);
        if (strchr(st, '/')) mark_private_def(st, def_private);
        var_meta_on_def(st, dm);
        return mk_var_cell(root_binding(env_root(env), st));
    }
    /* (def name "docstring" value): docstring → doc registry */
    if (valf->as.cons.tail != NIL &&
        valf->as.cons.tail->tag == CLOVE_LIST &&
        valf->as.cons.head != NIL &&
        valf->as.cons.head->tag == CLOVE_STRING) {
        def_doc = valf->as.cons.head;
        valf = valf->as.cons.tail;
    }
    Clove *val = eval(env, valf->as.cons.head);
    const char *st;
    /* def is always global; a redef without ^:private clears
     * the mark (Clojure resets var meta on redef) */
    {
        st = env_define_root(env_root(env), name, val);
        if (strchr(st, '/')) mark_private_def(st, def_private);
        if (def_doc != NIL) doc_put(st, def_doc->as.str, NULL);
        var_meta_on_def(st, dm);
    }
    /* Attach :name metadata to a def'd function (fresh per defn, so
     * no shared-cell hazard) the first time it's named, so
     * (:name (meta (resolve sym))) works for potemkin-style
     * import-def without clove having real vars. */
    if (val != NIL && val->tag == CLOVE_FN) {
        bool has_name = false;
        if (val->meta && val->meta->tag == CLOVE_MAP) {
            Clove *tmp; has_name = map_find(val->meta, mk_kw(intern("name", 4)), &tmp);
        }
        if (!has_name) {
            const char *slash = strrchr(name, '/');
            const char *bare = slash ? slash + 1 : name;
            Clove *m = (val->meta && val->meta->tag == CLOVE_MAP) ? val->meta : mk_map();
            val->meta = map_assoc(m, mk_kw(intern("name", 4)),
                                  mk_sym(intern(bare, strlen(bare))));
        }
    }
    return mk_var_cell(root_binding(env_root(env), st));   /* (def x 1) => #'user/x */
}

static __attribute__((noinline)) Clove *eval_set(CloveEnv *env, Clove *rest) {
    /* (set! var val) — only a var bound by binding, or one of
     * the vars clojure.main binds for every REPL/script. Any
     * other target (a field access) just evaluates val. */
    if (rest == NIL || rest->as.cons.tail == NIL || rest->as.cons.tail->tag != CLOVE_LIST)
        clove_error("set! needs a target and a value");
    Clove *place = rest->as.cons.head;
    Clove *val = eval(env, rest->as.cons.tail->as.cons.head);
    if (place == NIL || place->tag != CLOVE_SYMBOL) return val;
    for (CloveEnv *e = env; e && e->parent; e = e->parent)
        if (env_local_find(e, place->as.sym))
            clove_error("Can't set! local %s", place->as.symc.name);
    Binding *b = root_find(env_root(env), place->as.sym, place->as.symc.home_ns, false);
    if (!b) clove_error("set!: unable to resolve %s", place->as.symc.name);
    static const char *repl_bound[] = {
        "*warn-on-reflection*", "*unchecked-math*", "*print-length*",
        "*print-level*", "*print-meta*", "*print-namespace-maps*",
        "*math-context*", "*assert*", "*data-readers*",
        "*default-data-reader-fn*", "*compile-path*",
        "*command-line-args*", "*ns*", "*1", "*2", "*3", "*e", NULL };
    bool ok = dyn_bound(b);
    for (int i = 0; !ok && repl_bound[i]; i++) ok = !strcmp(b->name, repl_bound[i]);
    if (!ok) clove_error("Can't change/establish root binding of #'%s with set", b->name);
    b->value = val;
    return val;
}

static __attribute__((noinline)) Clove *eval_recur(CloveEnv *env, Clove *rest) {
    /* Evaluate each arg eagerly, then package into a sentinel
     * that the enclosing loop will catch. If nothing catches
     * it, a non-loop consumer (e.g. +) will hit the default
     * arm of its tag-switch and error out — that's our
     * runtime tail-position check. */
    size_t n = list_len(rest);
    if (n > 255) clove_error("recur: too many arguments");
    Clove *r = alloc(CLOVE_RECUR);
    Clove **vals = r->as.recur.iv;
    if (n > 3) {  /* spill flag set before any slot fills */
        vals = xmalloc(sizeof(Clove *) * n);
        r->as.recur.iv[0] = (Clove *)vals;
        r->as.recur.spill = true;
    }
    size_t i = 0;  /* n grows as slots fill — GC safety */
    for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail) {
        vals[i++] = eval(env, a->as.cons.head);
        r->as.recur.n = (uint8_t)i;
    }
    return r;
}

/* (loop [[a b] x] ..) => (loop [g x] (let [[a b] g] ..)) with fresh gensyms,
 * spliced into the source so it is rewritten once per site */
static __attribute__((noinline)) Clove *loop_desugar(CloveEnv *env, Clove *form, Clove *rest,
                                                    Clove *binds_vec, size_t nparams) {
    const char *SYM_LET = intern("let", 3), *SYM_LOOP = intern("loop", 4);
    static int loopg;
    Clove *gb[64], *lb[64];   /* new loop binds / let binds */
    if (nparams > 32) clove_error("loop: too many bindings");
    for (size_t i = 0; i < nparams; i++) {
        char nm[24];
        snprintf(nm, sizeof nm, "loop__%d", ++loopg);
        Clove *g = mk_sym(intern(nm, strlen(nm)));
        gb[i * 2] = g;
        gb[i * 2 + 1] = vec_nth(binds_vec, i * 2 + 1);
        lb[i * 2] = vec_nth(binds_vec, i * 2);
        lb[i * 2 + 1] = g;
    }
    Clove *letform = mk_cons(mk_sym(SYM_LET),
        mk_cons(mk_vector(lb, nparams * 2), rest->as.cons.tail));
    Clove *newform = mk_cons(mk_sym(SYM_LOOP),
        mk_cons(mk_vector(gb, nparams * 2), mk_cons(letform, NIL)));
    /* splice: desugar once per site, not per entry */
    form->as.cons.head = newform->as.cons.head;
    form->as.cons.tail = newform->as.cons.tail;
    return eval(env, newform);
}

static __attribute__((noinline)) Clove *eval_loop(CloveEnv *env, Clove *form, Clove *rest) {
    /* (loop [name1 init1 name2 init2 ...] body...) — like let,
     * but body re-runs whenever it produces a (recur ...) value. */
    Clove *binds_vec = rest->as.cons.head;
    if (binds_vec == NIL || binds_vec->tag != CLOVE_VECTOR ||
        vec_len(binds_vec) % 2 != 0)
        clove_error("loop needs an even-sized binding vector");
    size_t nparams = vec_len(binds_vec) / 2;
    /* Destructuring patterns: rewrite to gensym bindings with
     * an inner let, so recur rebinds the gensyms and the
     * patterns re-destructure each iteration (Clojure does
     * the same rewrite). */
    bool plain = true;
    for (size_t i = 0; i < nparams; i++)
        if (vec_nth(binds_vec, i * 2)->tag != CLOVE_SYMBOL) plain = false;
    if (!plain) return loop_desugar(env, form, rest, binds_vec, nparams);
    const char **names = xmalloc(sizeof(char *) * (nparams ? nparams : 1));
    CloveEnv *scope = env_new(env);
    for (size_t i = 0; i < nparams; i++) {
        names[i] = sym_name(vec_nth(binds_vec, i * 2), "loop binding");
        Clove *val = eval(scope, vec_nth(binds_vec, i * 2 + 1));
        env_define(scope, names[i], val);
    }
    Clove *body = rest->as.cons.tail;
    /* volatile: the recur sentinel owns the (possibly heap-spilled)
     * arg array read below, and env_new/env_define can collect —
     * an optimizer keeping only `rvals` (a malloc interior pointer
     * the conservative scan can't see) let the sweep free it
     * under us (ASan -O1 heap-use-after-free). Same as apply's. */
    Clove * volatile recur_keep = NIL;
    for (;;) {
        Clove *r = eval_body(scope, body);
        if (!(r && r->tag == CLOVE_RECUR)) {
            recur_keep = NIL;   /* a dead sentinel would pin its last values */
            free(names);
            return r;
        }
        recur_keep = r;

        if (r->as.recur.n != nparams)
            clove_error("recur arity mismatch: expected %zu, got %d",
                       nparams, (int)r->as.recur.n);
        Clove **rvals = r->as.recur.spill
            ? (Clove **)r->as.recur.iv[0] : r->as.recur.iv;
        /* Fresh binding frame each pass — a body that closes over a
         * loop var (e.g. (loop [x ..] (recur (conj acc (fn [] x))))
         * must capture THIS iteration's value, not see it mutated by
         * later passes. Old frames stay intact for their closures. */
        scope = env_new(env);
        for (size_t i = 0; i < nparams; i++)
            env_define(scope, names[i], rvals[i]);
        (void)recur_keep;
    }
}

/* (.-field obj), (.method obj args..): NULL when s names no such form */
static __attribute__((noinline)) Clove *eval_dot_form(CloveEnv *env, const char *s, Clove *rest) {
    /* (.-field obj): deftype field access -> field of the instance
     * map (clove represents a deftype instance as a tagged map) */
    if (s[0] == '.' && s[1] == '-' && s[2] &&
        rest != NIL && rest->tag == CLOVE_LIST) {
        Clove *obj = eval(env, rest->as.cons.head);
        Clove *out;
        if (obj != NIL && obj->tag == CLOVE_MAP &&
            map_find(obj, mk_kw(intern(s + 2, strlen(s + 2))), &out))
            return out;
        return NIL;
    }
    /* (.foo obj args..) where a global .foo shim exists (host
     * interop like .write/.get): an instance that implements foo
     * itself -- reify, proxy, deftype -- wins, as a Java override
     * would; anything else gets the shim. Args are evaluated once,
     * here, either way. */
    if (s[0] == '.' && s[1] && s[1] != '-' &&
        rest != NIL && rest->tag == CLOVE_LIST) {
        Binding *gb = method_noted(s) ? root_find(env_root(env), s, NULL, false) : NULL;
        Clove *gf = gb ? gb->value : NULL;
        if (gf && gf != NIL &&
            ((gf->tag == CLOVE_FN && !gf->as.fn.is_macro) || gf->tag == CLOVE_NATIVE) &&
            list_len(rest) <= 64) {
            Clove *dargv[64]; int dn = 0;
            for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail)
                dargv[dn++] = eval(env, a->as.cons.head);
            Clove *out;
            if (dargv[0] != NIL && dargv[0]->tag == CLOVE_MAP &&
                dispatch_deftype_method(env, dargv[0], s + 1, dargv + 1, dn - 1, &out))
                return out;
            return apply(env, gf, dargv, dn);
        }
    }
    /* (.foo x): if .foo is not a defined method, treat as a deftype
     * field access (Java's field-access syntax === method syntax) */
    if (s[0] == '.' && s[1] && s[1] != '-' &&
        rest != NIL && rest->tag == CLOVE_LIST &&
        !root_find(env_root(env), s, NULL, false)) {
        Clove *obj = eval(env, rest->as.cons.head);
        Clove *out;
        /* (.method obj args..): route to the deftype's method (sans
         * dot) — a reify/deftype's own methods, e.g. a Comparator's
         * .compare, aren't predefined global .fns. */
        Clove *margv[64]; int mn = 0;
        for (Clove *a = rest->as.cons.tail; a && a->tag == CLOVE_LIST && mn < 64;
             a = a->as.cons.tail)
            margv[mn++] = eval(env, a->as.cons.head);
        if (dispatch_deftype_method(env, obj, s + 1, margv, mn, &out)) return out;
        /* a reify keeps its methods per-instance in :clove/impls */
        if (obj != NIL && obj->tag == CLOVE_MAP) {
            Clove *impls, *m;
            if (map_find(obj, mk_kw(intern("clove/impls", 11)), &impls) &&
                impls != NIL && impls->tag == CLOVE_MAP &&
                map_find(impls, mk_sym(intern(s + 1, strlen(s + 1))), &m)) {
                Clove *iargv[65]; iargv[0] = obj;
                for (int i = 0; i < mn; i++) iargv[i + 1] = margv[i];
                return apply(env, m, iargv, mn + 1);
            }
        }
        /* one arg, no such method -> field access on the instance map */
        if (rest->as.cons.tail == NIL && obj != NIL && obj->tag == CLOVE_MAP &&
            map_find(obj, mk_kw(intern(s + 1, strlen(s + 1))), &out))
            return out;
        err_token = s;
        clove_error("I don't know what `%s` refers to.", s);
    }
    return NULL;
}

static Clove *eval_inner(CloveEnv *env, Clove *form) {
    if (form == NULL || form == NIL) return NIL;
    switch (form->tag) {
        case CLOVE_INT: case CLOVE_DOUBLE: case CLOVE_BOOL: case CLOVE_NIL: case CLOVE_EMPTY:
        case CLOVE_BIGINT: case CLOVE_RATIO: case CLOVE_BIGDEC: case CLOVE_VAR:
        case CLOVE_STRING: case CLOVE_CHAR: case CLOVE_KEYWORD: case CLOVE_FN: case CLOVE_NATIVE:
        case CLOVE_THASH:
        case CLOVE_ATOM: case CLOVE_TVEC: case CLOVE_CORO: case CLOVE_IARRAY:
        case CLOVE_SORTED:  /* a constructed sorted coll has no reader literal */
        case CLOVE_TNODE:   /* internal sorted-tree node; self-evaluates if it leaks */
        case CLOVE_RECUR:   /* not produced by the reader; appears only inside loop */
        case CLOVE_CHUNK:   /* internal; self-evaluates if it ever leaks */
            return form;
        case CLOVE_LAZY:
            /* Lazy seqs ARE seqs: in form position (e.g. a macro expansion
             * built with lazy concat) they evaluate as call forms. */
            return eval(env, to_seq(form));
        case CLOVE_FREE:
            clove_error("internal: evaluated a freed value (GC bug)");
        case CLOVE_VECTOR: {
            /* Vector literals evaluate each element: [(+ 1 2)] => [3].
             * len grows as slots fill so a mid-eval GC marks exactly the
             * elements written so far. */
            Clove *v = mk_empty_vec();
            for (size_t i = 0; i < vec_len(form); i++)
                v = vec_conj1(v, eval(env, vec_nth(form, i)));
            if (form->meta) v = with_meta_of(v, eval_form_meta(env, form));
            return v;
        }
        case CLOVE_MAP: {
            /* Map literal: evaluate each key/value form, assoc into a fresh
             * map. Clojure evaluates the entries in SOURCE order -- a small
             * map literal is an array-map, whose seq is insertion order -- so
             * {:result (f) :values @acc} runs f before reading acc. A HAMT has
             * no source order, so walk the reader's original k/v form list
             * when we have it (every map literal) and fall back to hash order
             * for a map form built some other way, e.g. by a macro. */
            Clove *m = mk_map();
            Clove *ord = form->as.map.lit_order;
            if (ord) {
                for (Clove *l = ord; l && l->tag == CLOVE_LIST;
                     l = l->as.cons.tail->as.cons.tail) {
                    Clove *k = eval(env, l->as.cons.head);
                    Clove *val = eval(env, l->as.cons.tail->as.cons.head);
                    size_t before = m->as.map.count;
                    m = map_assoc(m, k, val);
                    /* the reader rejects {:a 1 :a 2}; keys that only collide
                     * once evaluated, (let [x 1] {x 1 1 2}), are caught here,
                     * as Clojure's runtime map construction does */
                    if (m->as.map.count == before) {
                        SBuf kb = {0}; print_to(&kb, k, true);
                        static SBuf dk;   /* clove_error copies; reused, never leaked */
                        dk.len = 0;
                        sb_puts(&dk, kb.data ? kb.data : "");
                        free(kb.data);
                        clove_error("Duplicate key: %s", dk.data);
                    }
                }
            } else {
                for (Clove *e = map_entry_list(form); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                    Clove *k = eval(env, e->as.cons.head->as.cons.head);
                    Clove *val = eval(env, e->as.cons.head->as.cons.tail);
                    m = map_assoc(m, k, val);
                }
            }
            if (form->meta) m = with_meta_of(m, eval_form_meta(env, form));
            return m;
        }
        case CLOVE_SET: {
            /* Set literal: evaluate each element form. */
            Clove *s = mk_set();
            for (Clove *e = set_element_list(form); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
                s = set_conj(s, eval(env, e->as.cons.head));
            if (form->meta) s = with_meta_of(s, eval_form_meta(env, form));
            return s;
        }
        case CLOVE_HNODE:
            clove_error("internal: evaluated a HAMT node");
        case CLOVE_SYMBOL:
            return resolve_symbol(env, form);
        case CLOVE_LIST: {
            /* Macro expansions built with lazy concat/map can carry LAZY
             * tails mid-chain; every special-form walker iterates raw cons
             * tails and would silently truncate. Realize once, up front. */
            {
                Clove *l = form;
                while (l->tag == CLOVE_LIST) l = l->as.cons.tail;
                if (l != NIL && l->tag == CLOVE_LAZY) form = to_seq(form);
            }
            Clove *head = form->as.cons.head;
            Clove *rest = form->as.cons.tail;

            /* Special forms — dispatch by interned symbol pointer. A head that
             * resolved to an ordinary call last time is flagged `plain`, so we
             * skip the strip + dot + special-form cascade on every repeat. */
            if (head->tag == CLOVE_SYMBOL && !head->as.symc.plain) {
                const char *s = strip_core_qualifier(head->as.sym);
                if (s[0] == '.') {
                    Clove *r = eval_dot_form(env, s, rest);
                    if (r) return r;
                }
                static const char *SYM_QUOTE, *SYM_IF, *SYM_DO, *SYM_DEF, *SYM_LET, *SYM_FN, *SYM_LOOP, *SYM_RECUR,
                                  *SYM_AND, *SYM_OR, *SYM_WHEN, *SYM_COND, *SYM_DEFN,
                                  *SYM_DEFMACRO, *SYM_QUASIQUOTE, *SYM_TRY;
                if (!SYM_QUOTE) {
                    SYM_QUOTE = intern("quote", 5); SYM_IF = intern("if", 2);
                    SYM_DO = intern("do", 2);       SYM_DEF = intern("def", 3);
                    SYM_LET = intern("let", 3);     SYM_FN = intern("fn", 2);
                    SYM_LOOP = intern("loop", 4);   SYM_RECUR = intern("recur", 5);
                    SYM_AND = intern("and", 3);     SYM_OR = intern("or", 2);
                    SYM_WHEN = intern("when", 4);   SYM_COND = intern("cond", 4);
                    SYM_DEFN = intern("defn", 4);
                    SYM_DEFMACRO = intern("defmacro", 8);
                    SYM_QUASIQUOTE = intern("quasiquote", 10);
                    SYM_TRY = intern("try", 3);
                }
                {
                    /* A top-level #_form (or #?@ branch) arrives as the
                     * reader's splice marker — evaluate to nil / last. */
                    static const char *SYM_SPLICE;
                    if (!SYM_SPLICE) SYM_SPLICE = intern("**reader-splice**", 17);
                    if (s == SYM_SPLICE) {
                        /* payload: list of forms to splice (nil for #_) */
                        Clove *items = rest != NIL ? rest->as.cons.head : NIL;
                        Clove *r = NIL;
                        for (Clove *c = items; c && c->tag == CLOVE_LIST; c = c->as.cons.tail)
                            r = eval(env, c->as.cons.head);
                        return r;
                    }
                }
                if (s == SYM_TRY) return eval_try(env, rest);
                {
                    static const char *SYM_NS, *SYM_REQUIRE, *SYM_USE, *SYM_IMPORT;
                    if (!SYM_NS) {
                        SYM_NS = intern("ns", 2);
                        SYM_REQUIRE = intern("require", 7);
                        SYM_USE = intern("use", 3);
                        SYM_IMPORT = intern("import", 6);
                    }
                    /* import is a compat no-op (flat globals already match the
                     * universal alias convention); `use` is a real macro
                     * (require + refer-all) defined in the preamble, so it must
                     * fall through to macro resolution rather than short-circuit. */
                    if (s == SYM_IMPORT) return NIL;
                    if (s == SYM_NS) return eval_ns(env, rest);
                    (void)SYM_REQUIRE; (void)SYM_USE;
                }
                {
                    static const char *SYM_BINDING, *SYM_WITH_REDEFS;
                    if (!SYM_BINDING) {
                        SYM_BINDING = intern("binding", 7);
                        SYM_WITH_REDEFS = intern("with-redefs", 11);
                    }
                    if (s == SYM_BINDING || s == SYM_WITH_REDEFS) return eval_binding(env, s == SYM_BINDING, rest);
                }
                if (s == SYM_QUASIQUOTE) { Clove *gs = NULL; return qq_expand(env, rest->as.cons.head, &gs); }
                if (s == SYM_DEFMACRO) return eval_defmacro(env, rest);
                if (s == SYM_DEFN) return eval_defn(env, rest);
                if (s == SYM_QUOTE) return rest->as.cons.head;
                if (s == SYM_IF) {
                    need_args(rest, 2, "if");
                    Clove *test = eval(env, rest->as.cons.head);
                    Clove *then = rest->as.cons.tail->as.cons.head;
                    Clove *els  = rest->as.cons.tail->as.cons.tail;
                    if (is_truthy(test)) return eval(env, then);
                    return els == NIL ? NIL : eval(env, els->as.cons.head);
                }
                if (s == SYM_DO) return eval_body(env, rest);
                if (s == SYM_DEF) return eval_def(env, rest);
                if (s == SYM_LET && !head_shadowed(env, head->as.sym)) {
                    /* (let [a 1 b 2] body...) — bindings live in a vector. */
                    Clove *binds_vec = rest->as.cons.head;
                    if (binds_vec == NIL || binds_vec->tag != CLOVE_VECTOR ||
                        vec_len(binds_vec) % 2 != 0)
                        clove_error("let needs an even-sized binding vector");
                    CloveEnv *scope = env_new(env);
                    for (size_t i = 0; i < vec_len(binds_vec); i += 2) {
                        Clove *val = eval(scope, vec_nth(binds_vec, i + 1));
                        /* a closure holds this frame: bind into a child so
                         * a later same-name binding doesn't leak into it */
                        if (scope->captured) scope = env_new(scope);
                        destructure(scope, vec_nth(binds_vec, i), val);
                        STACK_SCRUB_HERE();
                    }
                    return eval_body(scope, rest->as.cons.tail);
                }
                static const char *SYM_LETFN, *SYM_SET;
                if (!SYM_LETFN) { SYM_LETFN = intern("letfn*", 6); SYM_SET = intern("set!", 4); }
                if (s == SYM_SET && !head_shadowed(env, head->as.sym)) return eval_set(env, rest);
                if (s == SYM_LETFN && !head_shadowed(env, head->as.sym)) {
                    /* (letfn* [f (fn ..) g (fn ..)] body) — every fn closes
                     * over one frame holding all the names */
                    Clove *bv = rest->as.cons.head;
                    if (bv == NIL || bv->tag != CLOVE_VECTOR || vec_len(bv) % 2 != 0)
                        clove_error("letfn needs an even-sized binding vector");
                    CloveEnv *scope = env_new(env);
                    for (size_t i = 0; i < vec_len(bv); i += 2)
                        env_define(scope, sym_name(vec_nth(bv, i), "letfn"), NIL);
                    for (size_t i = 0; i < vec_len(bv); i += 2) {
                        Clove *f = eval(scope, vec_nth(bv, i + 1));
                        *env_local_find(scope, vec_nth(bv, i)->as.sym) = f;
                    }
                    return eval_body(scope, rest->as.cons.tail);
                }
                /* and/or/when/cond are macros in real Clojure; until defmacro
                 * lands they are special forms (they must short-circuit). */
                if (s == SYM_AND) {
                    Clove *r = TRUE;
                    for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail) {
                        r = eval(env, a->as.cons.head);
                        if (!is_truthy(r)) return r;
                    }
                    return r;
                }
                if (s == SYM_OR) {
                    Clove *r = NIL;
                    for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail) {
                        r = eval(env, a->as.cons.head);
                        if (is_truthy(r)) return r;
                    }
                    return r;
                }
                if (s == SYM_WHEN) {
                    need_args(rest, 1, "when");
                    if (!is_truthy(eval(env, rest->as.cons.head))) return NIL;
                    return eval_body(env, rest->as.cons.tail);
                }
                if (s == SYM_COND) {
                    static const char *SYM_ELSE;
                    if (!SYM_ELSE) SYM_ELSE = intern("else", 4);
                    for (Clove *c = rest; c && c->tag == CLOVE_LIST; c = c->as.cons.tail->as.cons.tail) {
                        if (c->as.cons.tail == NIL) clove_error("cond requires an even number of forms");
                        Clove *test = c->as.cons.head;
                        bool is_else = test->tag == CLOVE_KEYWORD && test->as.kw == SYM_ELSE;
                        if (is_else || is_truthy(eval(env, test)))
                            return eval(env, c->as.cons.tail->as.cons.head);
                    }
                    return NIL;
                }
                if (s == SYM_RECUR) return eval_recur(env, rest);
                if (s == SYM_LOOP && !head_shadowed(env, head->as.sym)) return eval_loop(env, form, rest);
                {
                    static const char *SYM_LAZY_SEQ;
                    if (!SYM_LAZY_SEQ) SYM_LAZY_SEQ = intern("lazy-seq", 8);
                    if (s == SYM_LAZY_SEQ) {
                        /* (lazy-seq body...) => lazy cell over (fn [] body...) */
                        Clove *thunk = make_fn(env, mk_cons(mk_empty_vec(), rest), false);
                        Clove *l = alloc(CLOVE_LAZY);  /* union zeroed: done=false */
                        l->as.lazy.thunk = thunk;
                        return l;
                    }
                }
                if (s == SYM_FN && !head_shadowed(env, head->as.sym)) {
                    /* (fn [x] ...) | (fn ([x] ...) ...) | (fn name [x] ...)
                     * Named fns see themselves via late binding: the name is
                     * defined into the closure env after construction. */
                    Clove *body = rest;
                    const char *self_name = NULL;
                    if (body != NIL && body->as.cons.head->tag == CLOVE_SYMBOL) {
                        self_name = body->as.cons.head->as.sym;
                        body = body->as.cons.tail;
                    }
                    /* metadata on the fn form is the fn's metadata */
                    Clove *fm = form_has_user_meta(form) ? eval_form_meta(env, form) : NULL;
                    if (!self_name) {
                        Clove *f = make_fn(env, body, false);
                        if (fm) f->meta = fm;
                        return f;
                    }
                    CloveEnv *fenv = env_new(env);
                    Clove *f = make_fn(fenv, body, false);
                    if (fm) f->meta = fm;
                    env_define(fenv, self_name, f);
                    return f;
                }
                /* Fell through every special/dot form → an ordinary call. Cache
                 * it on the head cell so repeats skip the cascade. Unqualified
                 * only: then strip_core_qualifier was a guaranteed no-op and the
                 * classification can't change under a later alias. */
                if (!strchr(head->as.sym, '/')) head->as.symc.plain = true;
            }

            /* Application. Macros get the unevaluated forms; the expansion
             * is then evaluated in the caller's environment. */
            Clove *fn = eval(env, head);
            /* (Math/PI), (Long/MAX_VALUE): a static field called is its value */
            if (rest == NIL && head->tag == CLOVE_SYMBOL && strchr(head->as.sym, '/') &&
                is_static_field(fn)) return fn;
            size_t base = vsp;
            Clove *mfn = fn->tag == CLOVE_FN ? (fn->as.fn.is_macro ? fn : NULL)
                      : fn->tag == CLOVE_VAR ? macro_fn_of(env, fn) : NULL;
            if (mfn) {
                for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail)
                    vpush(a->as.cons.head);    /* unevaluated forms */
                Clove *expansion = macro_expand1(env, mfn, &vstack[base], (int)(vsp - base), form);
                vsp = base;
                /* Splice the expansion into the call site: each macro use
                 * expands ONCE (like compiled Clojure — re-expansion was
                 * ~5%+ of hot loops). Redefining a macro doesn't reach
                 * already-spliced sites, matching JVM compiled code. */
                if (expansion != NIL && expansion->tag == CLOVE_LIST) {
                    form->as.cons.head = expansion->as.cons.head;
                    form->as.cons.tail = expansion->as.cons.tail;
                } else {
                    Clove *one = mk_cons(expansion, NIL);  /* (do <atom>) */
                    form->as.cons.head = mk_sym(intern("do", 2));
                    form->as.cons.tail = one;
                }
                return eval(env, expansion);
            }
            for (Clove *a = rest; a && a->tag == CLOVE_LIST; a = a->as.cons.tail)
                vpush(eval(env, a->as.cons.head));
            Clove *result = apply(env, fn, &vstack[base], (int)(vsp - base));
            vsp = base;
            return result;
        }
    }
    return NIL;
}

/* ───── Printer ──────────────────────────────────────────────────────── */

/* Format a double like Clojure's Double.toString: the SHORTEST decimal that
 * round-trips, with decimal notation for 1e-3 <= |d| < 1e7 and d.dddExx
 * scientific otherwise; ##NaN / ##Inf / ##-Inf for non-finite. (C's %g loses
 * precision at its 6-sig-fig default and uses an "e+NN" exponent.) */
static void format_double(SBuf *sb, double d) {
    if (isnan(d)) { sb_puts(sb, "##NaN"); return; }
    if (isinf(d)) { sb_puts(sb, d < 0 ? "##-Inf" : "##Inf"); return; }
    if (d == 0.0) { sb_puts(sb, signbit(d) ? "-0.0" : "0.0"); return; }
    /* fewest significant digits that parse back to exactly d */
    int prec = 17;
    char tmp[64];
    for (int p = 1; p <= 17; p++) {
        snprintf(tmp, sizeof tmp, "%.*e", p - 1, d);
        if (strtod(tmp, NULL) == d) { prec = p; break; }
    }
    snprintf(tmp, sizeof tmp, "%.*e", prec - 1, d);   /* -d.ddde±xx */
    char digits[20]; int ndig = 0, exp10 = 0; bool neg = false;
    const char *q = tmp;
    if (*q == '-') { neg = true; q++; }
    digits[ndig++] = *q++;                              /* leading digit */
    if (*q == '.') q++;
    while (*q && *q != 'e' && *q != 'E') digits[ndig++] = *q++;
    if (*q == 'e' || *q == 'E') exp10 = atoi(q + 1);
    while (ndig > 1 && digits[ndig - 1] == '0') ndig--; /* trim trailing zeros */
    digits[ndig] = '\0';
    if (neg) sb_putc(sb, '-');
    if (exp10 >= -3 && exp10 < 7) {                     /* decimal notation */
        if (exp10 >= 0) {
            int intlen = exp10 + 1;
            for (int i = 0; i < intlen; i++) sb_putc(sb, i < ndig ? digits[i] : '0');
            sb_putc(sb, '.');
            if (intlen >= ndig) sb_putc(sb, '0');
            else for (int i = intlen; i < ndig; i++) sb_putc(sb, digits[i]);
        } else {
            sb_puts(sb, "0.");
            for (int i = 0; i < -exp10 - 1; i++) sb_putc(sb, '0');
            for (int i = 0; i < ndig; i++) sb_putc(sb, digits[i]);
        }
    } else {                                            /* d.dddExx scientific */
        sb_putc(sb, digits[0]);
        sb_putc(sb, '.');
        if (ndig == 1) sb_putc(sb, '0');
        else for (int i = 1; i < ndig; i++) sb_putc(sb, digits[i]);
        char ebuf[8]; snprintf(ebuf, sizeof ebuf, "E%d", exp10);
        sb_puts(sb, ebuf);
    }
}

static const char *kw_message(void);
static const char *kw_data(void);
/* ── printing exceptions ──
 * An exception value (an ex-info map, or an interpreter error string, carrying
 * a Throwable class in its :type meta) prints as the JVM does: str gives
 * Throwable.toString ("java.lang.Exception: msg"), pr/print the #error map. */
static bool exc_printable(Clove *v) {
    if (v == NULL || v == NIL || (v->tag != CLOVE_MAP && v->tag != CLOVE_STRING)) return false;
    const char *ec = exc_class_of(v);
    return ec && exc_isa(ec, "Throwable");
}
static void exc_qual_name(SBuf *sb, const char *c) {
    static const char *const pk[][2] = {
        {"ExceptionInfo", "clojure.lang."}, {"ArityException", "clojure.lang."},
        {"IOException", "java.io."}, {"FileNotFoundException", "java.io."},
        {"EOFException", "java.io."}, {"UncheckedIOException", "java.io."},
        {"UnknownHostException", "java.net."}, {"SocketException", "java.net."},
        {"ConnectException", "java.net."},
        {"NoSuchElementException", "java.util."}, {"ConcurrentModificationException", "java.util."},
        {"TimeoutException", "java.util.concurrent."}, {"ExecutionException", "java.util.concurrent."},
    };
    const char *pre = "java.lang.";
    for (size_t i = 0; i < sizeof pk / sizeof pk[0]; i++)
        if (!strcmp(pk[i][0], c)) { pre = pk[i][1]; break; }
    sb_puts(sb, pre); sb_puts(sb, c);
}
static void exc_parts(Clove *v, Clove **msg, Clove **data, Clove **cause) {
    *msg = NIL; *data = NIL; *cause = NIL;
    if (v->tag == CLOVE_STRING) { *msg = mk_str(v->as.str, strlen(v->as.str)); return; }
    map_find(v, mk_kw(kw_message()), msg);
    if (exc_isa(exc_class_of(v), "ExceptionInfo")) map_find(v, mk_kw(kw_data()), data);
    map_find(v, mk_kw(intern("cause", 5)), cause);
}
static void exc_to_string(SBuf *sb, Clove *v) {
    Clove *msg, *data, *cause;
    exc_parts(v, &msg, &data, &cause);
    const char *ec = exc_class_of(v);
    exc_qual_name(sb, ec);
    if (msg != NIL) { sb_puts(sb, ": "); str_to(sb, msg); }
    if (exc_isa(ec, "ExceptionInfo")) { sb_putc(sb, ' '); print_to(sb, data, true); }
}
static void exc_print(SBuf *sb, Clove *v) {
    Clove *chain[64]; int n = 0;
    for (Clove *c = v; c && c != NIL && n < 64; ) {
        chain[n++] = c;
        Clove *m, *d, *cause;
        if (c->tag != CLOVE_MAP && c->tag != CLOVE_STRING) break;
        exc_parts(c, &m, &d, &cause);
        c = cause;
    }
    Clove *rm, *rd, *rc;
    Clove *root = chain[n - 1];
    if (root->tag == CLOVE_MAP || root->tag == CLOVE_STRING) exc_parts(root, &rm, &rd, &rc);
    else { rm = NIL; rd = NIL; }
    sb_puts(sb, "#error {\n :cause "); print_to(sb, rm, true);
    if (rd != NIL) { sb_puts(sb, "\n :data "); print_to(sb, rd, true); }
    sb_puts(sb, "\n :via\n [");
    for (int i = 0; i < n; i++) {
        Clove *m, *d, *cause;
        if (i) sb_puts(sb, "\n  ");
        const char *ec = (chain[i]->tag == CLOVE_MAP || chain[i]->tag == CLOVE_STRING) ? exc_class_of(chain[i]) : NULL;
        sb_puts(sb, "{:type ");
        exc_qual_name(sb, ec ? ec : "Throwable");
        if (chain[i]->tag == CLOVE_MAP || chain[i]->tag == CLOVE_STRING) {
            exc_parts(chain[i], &m, &d, &cause);
            if (m != NIL) { sb_puts(sb, "\n   :message "); print_to(sb, m, true); }
            if (d != NIL) { sb_puts(sb, "\n   :data "); print_to(sb, d, true); }
        }
        sb_putc(sb, '}');
    }
    sb_puts(sb, "]\n :trace\n []}");
}

/* *print-length* / *print-level* support. Printing is non-reentrant, so a
 * static depth counter suffices; the var values are read through cached root
 * bindings (a binding mutates in place, so the cache stays valid). -1 = unset. */
static int g_print_depth;
static Binding *g_plen_b, *g_plevel_b;
static int print_var_int(Binding **cache, const char *nm, size_t n) {
    if (!*cache && gc_root_envs[0])
        *cache = root_find(env_root(gc_root_envs[0]), intern(nm, n), NULL, false);
    Clove *v = *cache ? (*cache)->value : NIL;
    return (v != NIL && v->tag == CLOVE_INT) ? (int)v->as.i : -1;
}
#define PRINT_LEN()   print_var_int(&g_plen_b,   "*print-length*", 14)
#define PRINT_LEVEL() print_var_int(&g_plevel_b, "*print-level*",  13)
/* at a collection: true if we're too deep to print it (render "#" instead) */
static bool print_too_deep(void) { int l = PRINT_LEVEL(); return l >= 0 && g_print_depth >= l; }

/* UTF-8-encode one codepoint (1–4 bytes) into the buffer. */
static void sb_put_utf8(SBuf *sb, int32_t cp) {
    if (cp < 0x80) sb_putc(sb, (char)cp);
    else if (cp < 0x800) {
        sb_putc(sb, (char)(0xC0 | (cp >> 6)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(sb, (char)(0xE0 | (cp >> 12)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(sb, (char)(0xF0 | (cp >> 18)));
        sb_putc(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

/* readably=true  → pr semantics: strings get quotes (read-back form)
 * readably=false → print semantics: strings render raw, at every depth
 * Bigints/decimals carry their N/M suffix in BOTH (Clojure's print-method
 * emits it regardless of *print-readably*). `str` is a third thing -- Java's
 * toString -- and lives in str_to below. */
static void print_to(SBuf *sb, Clove *v, bool readably) {
    if (v == NULL || v == NIL) { sb_puts(sb, "nil"); return; }
    clove_check_stack();
    switch (v->tag) {
        case CLOVE_NIL: sb_puts(sb, "nil"); break;
        case CLOVE_EMPTY: sb_puts(sb, "()"); break;
        case CLOVE_BOOL: sb_puts(sb, v->as.b ? "true" : "false"); break;
        case CLOVE_INT: sb_printf(sb, "%lld", (long long)v->as.i); break;
        case CLOVE_IARRAY: sb_printf(sb, "#<%s-array %u>",
                                    v->as.iarr.dbl ? "double" : v->as.iarr.bytes ? "byte" : "int", v->as.iarr.n); break;
        case CLOVE_BIGINT: { char *s = big_to_decimal(v); sb_puts(sb, s); sb_putc(sb, 'N'); free(s); } break;
        case CLOVE_RATIO: { char *a = big_to_decimal(v->as.ratio.num), *b = big_to_decimal(v->as.ratio.den);
            sb_puts(sb, a); sb_putc(sb, '/'); sb_puts(sb, b); free(a); free(b); } break;
        case CLOVE_BIGDEC: bd_print(sb, v); sb_putc(sb, 'M'); break;
        case CLOVE_VAR:   /* a bare root name is a core or user-ns def */
            sb_puts(sb, "#'");
            if (!strchr(v->as.var.name, '/')) sb_puts(sb, core_name(v->as.var.name) ? "clojure.core/" : "user/");
            sb_puts(sb, v->as.var.name);
            break;
        case CLOVE_DOUBLE: format_double(sb, v->as.d); break;
        case CLOVE_SYMBOL: sb_puts(sb, v->as.sym); break;
        case CLOVE_KEYWORD: sb_putc(sb, ':'); sb_puts(sb, v->as.kw); break;
        case CLOVE_STRING:
            if (v->meta && exc_printable(v)) { exc_print(sb, v); break; }
            if (v->meta) {   /* a #"..."/re-pattern carries {:regex true} → #"..." */
                Clove *rg;
                if (map_find(v->meta, mk_kw(intern("regex", 5)), &rg) && is_truthy(rg)) {
                    sb_putc(sb, '#'); sb_putc(sb, '"');
                    sb_putn(sb, v->as.str, v->as.strx.nbytes);
                    sb_putc(sb, '"');
                    break;
                }
            }
            if (readably) {
                sb_putc(sb, '"');
                const char *c = v->as.str, *end = c + v->as.strx.nbytes;
                for (; c < end; c++) {
                    switch (*c) {
                        case '\n': sb_puts(sb, "\\n");  break;
                        case '\t': sb_puts(sb, "\\t");  break;
                        case '\r': sb_puts(sb, "\\r");  break;
                        case '\b': sb_puts(sb, "\\b");  break;
                        case '\f': sb_puts(sb, "\\f");  break;
                        case '\\': sb_puts(sb, "\\\\"); break;
                        case '"':  sb_puts(sb, "\\\""); break;
                        default:   sb_putc(sb, *c);
                    }
                }
                sb_putc(sb, '"');
            } else sb_putn(sb, v->as.str, v->as.strx.nbytes);
            break;
        case CLOVE_CHAR: {
            int32_t cp = v->as.chr;
            if (readably) {
                /* round-trips through the reader: named, then printable
                 * ASCII as \x, else \uXXXX. */
                switch (cp) {
                    case '\n': sb_puts(sb, "\\newline"); break;
                    case ' ':  sb_puts(sb, "\\space"); break;
                    case '\t': sb_puts(sb, "\\tab"); break;
                    case '\r': sb_puts(sb, "\\return"); break;
                    case '\f': sb_puts(sb, "\\formfeed"); break;
                    case '\b': sb_puts(sb, "\\backspace"); break;
                    default:
                        if (cp >= 33 && cp < 127) { sb_putc(sb, '\\'); sb_putc(sb, (char)cp); }
                        else if (cp >= 127) {       /* printable non-ASCII: \<utf8>, like Clojure */
                            sb_putc(sb, '\\');
                            sb_put_utf8(sb, cp);
                        }
                        else { char tmp[8]; snprintf(tmp, sizeof tmp, "\\u%04X", cp); sb_puts(sb, tmp); }
                }
            } else {                       /* (str \a) => "a": UTF-8 encode */
                sb_put_utf8(sb, cp);
            }
            break;
        }
        case CLOVE_LIST: {
            if (print_too_deep()) { sb_putc(sb, '#'); break; }
            sb_putc(sb, '(');
            bool first = true; int plen = PRINT_LEN(), cnt = 0;
            g_print_depth++;
            /* seq1 step: a lazy tail (cons onto lazy-seq) keeps printing */
            for (Clove *l = v; l && l->tag == CLOVE_LIST; l = seq1(l->as.cons.tail)) {
                if (!first) sb_putc(sb, ' ');
                first = false;
                if (plen >= 0 && cnt >= plen) { sb_puts(sb, "..."); break; }
                print_to(sb, l->as.cons.head, readably);
                cnt++;
            }
            g_print_depth--;
            sb_putc(sb, ')');
            break;
        }
        case CLOVE_VECTOR: {
            if (print_too_deep()) { sb_putc(sb, '#'); break; }
            sb_putc(sb, '[');
            int plen = PRINT_LEN();
            g_print_depth++;
            for (size_t i = 0; i < vec_len(v); i++) {
                if (i) sb_putc(sb, ' ');
                if (plen >= 0 && (int)i >= plen) { sb_puts(sb, "..."); break; }
                print_to(sb, vec_nth(v, i), readably);
            }
            g_print_depth--;
            sb_putc(sb, ']');
            break;
        }
        case CLOVE_MAP: {
            if (v->meta && exc_printable(v)) { exc_print(sb, v); break; }
            /* a StringBuilder ({:clove/type :StringBuilder :v <atom-of-string>})
             * renders as its accumulated content — so (str sb) gives the token */
            Clove *ty = NULL;
            if (map_find(v, mk_kw(intern("clove/type", 10)), &ty) &&
                ty == mk_kw(intern("StringBuilder", 13))) {
                Clove *vv;
                if (map_find(v, mk_kw(intern("v", 1)), &vv) && vv != NIL &&
                    vv->tag == CLOVE_ATOM && vv->as.atom.value != NIL &&
                    vv->as.atom.value->tag == CLOVE_STRING)
                    sb_puts(sb, vv->as.atom.value->as.str);
                break;
            }
            /* #uuid "…" and #inst "…" print as their reader literals (pr AND
             * print, as on the JVM); str gives the bare string (str_to). */
            if (ty == mk_kw(intern("File", 4))) {
                Clove *fp = file_path_of(v);
                if (fp) {
                    char hb[32]; snprintf(hb, sizeof hb, "%08x", (unsigned)(clove_hash(fp) & 0x7fffffff));
                    sb_puts(sb, "#object[java.io.File 0x"); sb_puts(sb, hb); sb_puts(sb, " \"");
                    sb_puts(sb, fp->as.str); sb_puts(sb, "\"]");
                    break;
                }
            }
            if (ty == mk_kw(intern("UUID", 4))) {
                Clove *sv;
                if (map_find(v, mk_kw(intern("s", 1)), &sv) && sv != NIL && sv->tag == CLOVE_STRING) {
                    sb_puts(sb, "#uuid \""); sb_puts(sb, sv->as.str); sb_putc(sb, '"');
                    break;
                }
            }
            if (ty == mk_kw(intern("Date", 4))) {
                Clove *mv;
                if (map_find(v, mk_kw(intern("ms", 2)), &mv) && mv != NIL && mv->tag == CLOVE_INT) {
                    int64_t ms = mv->as.i, days = ms / 86400000, rem = ms % 86400000;
                    if (rem < 0) { rem += 86400000; days--; }
                    int64_t y; int m, d;
                    civil_from_days(days, &y, &m, &d);
                    char buf[64];
                    snprintf(buf, sizeof buf, "#inst \"%04lld-%02d-%02dT%02d:%02d:%02d.%03d-00:00\"",
                             (long long)y, m, d, (int)(rem / 3600000), (int)(rem / 60000 % 60),
                             (int)(rem / 1000 % 60), (int)(rem % 1000));
                    sb_puts(sb, buf);
                    break;
                }
            }
            /* a map-like deftype (priority-map) prints as the map it stands for */
            if (ty != NULL) {
                Clove *as;
                if (dispatch_deftype_method(gc_root_envs[0], v, "clove/as-map", NULL, 0, &as) &&
                    as != v) {
                    print_to(sb, as, readably);
                    break;
                }
            }
            /* (str x) on a deftype with a toString method renders via toString
             * (hiccup's RawString); pr-str / print keep the structural map form.
             * `out != v` guards a toString that returns its own instance. */
            if (!readably && ty != NULL) {
                Clove *out;
                if (dispatch_deftype_method(gc_root_envs[0], v, "toString", NULL, 0, &out) &&
                    out != v) {
                    str_to(sb, out);
                    break;
                }
                /* a reify keeps its methods per-instance in :clove/impls */
                Clove *impls, *ts;
                if (map_find(v, mk_kw(intern("clove/impls", 11)), &impls) &&
                    impls != NIL && impls->tag == CLOVE_MAP &&
                    map_find(impls, mk_sym(intern("toString", 8)), &ts) && ts != NIL) {
                    Clove *args1[1] = { v };
                    Clove *rr = apply(gc_root_envs[0], ts, args1, 1);
                    if (rr != v) { str_to(sb, rr); break; }
                }
            }
            (void)ty;
            if (print_too_deep()) { sb_putc(sb, '#'); break; }
            sb_putc(sb, '{');
            bool first = true; int plen = PRINT_LEN(), cnt = 0;
            g_print_depth++;
            for (Clove *e = map_entry_list(v); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                if (!first) sb_puts(sb, ", ");
                first = false;
                if (plen >= 0 && cnt >= plen) { sb_puts(sb, "..."); break; }
                print_to(sb, e->as.cons.head->as.cons.head, readably);
                sb_putc(sb, ' ');
                print_to(sb, e->as.cons.head->as.cons.tail, readably);
                cnt++;
            }
            g_print_depth--;
            sb_putc(sb, '}');
            break;
        }
        case CLOVE_SET: {
            if (print_too_deep()) { sb_putc(sb, '#'); break; }
            sb_puts(sb, "#{");
            bool sfirst = true; int plen = PRINT_LEN(), cnt = 0;
            g_print_depth++;
            for (Clove *e = set_element_list(v); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                if (!sfirst) sb_putc(sb, ' ');
                sfirst = false;
                if (plen >= 0 && cnt >= plen) { sb_puts(sb, "..."); break; }
                print_to(sb, e->as.cons.head, readably);
                cnt++;
            }
            g_print_depth--;
            sb_putc(sb, '}');
            break;
        }
        case CLOVE_SORTED: {
            /* a sorted map's entries are [k v] vectors; a sorted set's are bare */
            bool is_map = v->as.sorted.is_map;
            sb_puts(sb, is_map ? "{" : "#{");
            bool first = true;
            for (Clove *e = sorted_entry_list(v); e != NIL; e = e->as.cons.tail) {
                if (!first) sb_puts(sb, is_map ? ", " : " ");
                first = false;
                Clove *ent = e->as.cons.head;
                if (is_map) {
                    print_to(sb, vec_nth(ent, 0), readably);
                    sb_putc(sb, ' ');
                    print_to(sb, vec_nth(ent, 1), readably);
                } else {
                    print_to(sb, ent, readably);
                }
            }
            sb_putc(sb, '}');
            break;
        }
        case CLOVE_TVEC:  sb_puts(sb, "#<transient-vector>"); break;
        case CLOVE_THASH: sb_puts(sb, v->as.map.is_set ? "#<transient-set>" : "#<transient-map>"); break;
        case CLOVE_HNODE: sb_puts(sb, "#<hamt-node>"); break;  /* never user-visible */
        case CLOVE_TNODE: sb_puts(sb, "#<tree-node>"); break;  /* never user-visible */
        case CLOVE_FN: {   /* #<fn name [params] ...> when known — REPL/error clarity */
            sb_puts(sb, "#<fn");
            Clove *nm;
            if (v->meta && v->meta->tag == CLOVE_MAP &&
                map_find(v->meta, mk_kw(intern("name", 4)), &nm) &&
                nm != NIL && nm->tag == CLOVE_SYMBOL) {
                sb_putc(sb, ' ');
                sb_puts(sb, nm->as.sym);
            }
            int shown = 0;
            for (Clove *ar = v->as.fn.arities;
                 ar != NIL && ar->tag == CLOVE_LIST && shown < 3; ar = ar->as.cons.tail, shown++) {
                sb_puts(sb, " [");
                bool first = true;
                for (Clove *p = ar->as.cons.head->as.cons.head;
                     p != NIL && p->tag == CLOVE_LIST; p = p->as.cons.tail) {
                    if (!first) sb_putc(sb, ' ');
                    first = false;
                    print_to(sb, p->as.cons.head, readably);
                }
                sb_putc(sb, ']');
            }
            if (shown == 3) sb_puts(sb, " ...");
            sb_putc(sb, '>');
            break;
        }
        case CLOVE_NATIVE: sb_puts(sb, "#<native>"); break;
        case CLOVE_CORO:   sb_puts(sb, "#<coroutine>"); break;
        case CLOVE_ATOM:
            if (is_jcoll(v)) { print_to(sb, v->as.atom.value, readably); break; }
            sb_puts(sb, "#atom[");
            print_to(sb, v->as.atom.value, readably);
            sb_putc(sb, ']');
            break;
        case CLOVE_LAZY: { Clove *s = seq1(v);   /* ONE level: the list loop steps
            lazily and honors *print-length*, so infinite seqs print capped */
            print_to(sb, s == NIL ? EMPTY : s, readably); break; }
        case CLOVE_RECUR:  sb_puts(sb, "#<recur>"); break;
        case CLOVE_CHUNK:  sb_puts(sb, "#<chunk>"); break;
        case CLOVE_FREE:   sb_puts(sb, "#<freed!>"); break;  /* seeing this is a GC bug */
    }
}

static void print(Clove *v) {
    SBuf sb = {0};
    print_to(&sb, v, true);
    if (sb.data) { fwrite(sb.data, 1, sb.len, COUT); free(sb.data); }
}

/* str semantics = Java's toString, which is neither pr nor print:
 *   - a scalar renders raw: "a" → a, \c → c, and a BigInt/BigDecimal WITHOUT
 *     its N/M suffix ((str 1N) is "1" where (print-str 1N) is "1N")
 *   - a collection renders as pr would: (str ["a" 1N]) is "[\"a\" 1N]"
 * Tagged maps (records, deftypes, reify, StringBuilder) keep the print path,
 * which is where their toString dispatch lives. */
static void str_to(SBuf *sb, Clove *v) {
    if (v == NULL || v == NIL) { sb_puts(sb, "nil"); return; }
    switch (v->tag) {
        case CLOVE_BIGINT: { char *d = big_to_decimal(v); sb_puts(sb, d); free(d); } break;
        case CLOVE_BIGDEC: bd_print(sb, v); break;
        case CLOVE_LIST: case CLOVE_EMPTY: case CLOVE_LAZY: case CLOVE_VECTOR:
        case CLOVE_SET: case CLOVE_SORTED:
            print_to(sb, v, true); break;
        case CLOVE_STRING:   /* a regex's str is its source; an exception's its toString */
            if (v->meta && exc_printable(v)) exc_to_string(sb, v);
            else sb_putn(sb, v->as.str, v->as.strx.nbytes);
            break;
        case CLOVE_MAP: {
            Clove *ty, *sv;
            if (v->meta && exc_printable(v)) { exc_to_string(sb, v); break; }
            bool typed = map_find(v, mk_kw(intern("clove/type", 10)), &ty);
            if (typed && ty == mk_kw(intern("File", 4)) && file_path_of(v)) {
                sb_puts(sb, file_path_of(v)->as.str);   /* File.toString = its path */
                break;
            }
            if (typed && ty == mk_kw(intern("UUID", 4)) &&
                map_find(v, mk_kw(intern("s", 1)), &sv) && sv != NIL && sv->tag == CLOVE_STRING) {
                sb_puts(sb, sv->as.str);       /* UUID.toString */
                break;
            }
            if (typed && ty == mk_kw(intern("Date", 4))) {
                Clove *out;                     /* Date: its registered toString */
                if (dispatch_deftype_method(gc_root_envs[0], v, "toString", NULL, 0, &out) &&
                    out != v) { str_to(sb, out); break; }
            }
            print_to(sb, v, !typed);
            break;
        }
        default: print_to(sb, v, false); break;
    }
}

/* ── pretty printer ─────────────────────────────────────────────────────
 * Fits-or-breaks: render v flat; if the flat form overflows `width` from
 * column `col`, rewind and break the collection one element per line,
 * continuation lines aligned one past the opening bracket (map values sit
 * after their flat-printed key). Atoms and tagged instances never break.
 * Honors *print-length* like print_to. */
static void pp_spaces(SBuf *sb, int n) { for (int i = 0; i < n; i++) sb_putc(sb, ' '); }

/* Column the buffer's cursor sits at. Root pp calls start with an empty
 * buffer at column 0, so before the first newline the length IS the column. */
static int pp_cur_col(SBuf *sb) {
    for (size_t i = sb->len; i > 0; i--)
        if (sb->data[i - 1] == '\n') return (int)(sb->len - i);
    return (int)sb->len;
}

static void pp_to(SBuf *sb, Clove *v, int col, int width, int depth) {
    size_t start = sb->len;
    print_to(sb, v, true);
    if ((int)(sb->len - start) <= width - col || depth > 32 || v == NULL || v == NIL)
        return;
    int plen = PRINT_LEN(), cnt = 0;
    switch (v->tag) {
        case CLOVE_MAP: {
            Clove *ty;   /* tagged instances render via their flat/toString form */
            if (map_find(v, mk_kw(intern("clove/type", 10)), &ty)) return;
            sb->len = start;
            sb_putc(sb, '{');
            bool first = true;
            for (Clove *e = map_entry_list(v); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                if (!first) { sb_putc(sb, '\n'); pp_spaces(sb, col + 1); }
                first = false;
                if (plen >= 0 && cnt++ >= plen) { sb_puts(sb, "..."); break; }
                size_t kstart = sb->len;
                print_to(sb, e->as.cons.head->as.cons.head, true);
                sb_putc(sb, ' ');
                pp_to(sb, e->as.cons.head->as.cons.tail,
                      col + 1 + (int)(sb->len - kstart), width, depth + 1);
            }
            sb_putc(sb, '}');
            return;
        }
        case CLOVE_SORTED:
            if (v->as.sorted.is_map) {
                sb->len = start;
                sb_putc(sb, '{');
                bool first = true;
                for (Clove *e = sorted_entry_list(v); e != NIL && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                    if (!first) { sb_putc(sb, '\n'); pp_spaces(sb, col + 1); }
                    first = false;
                    if (plen >= 0 && cnt++ >= plen) { sb_puts(sb, "..."); break; }
                    Clove *ent = e->as.cons.head;
                    size_t kstart = sb->len;
                    print_to(sb, vec_nth(ent, 0), true);
                    sb_putc(sb, ' ');
                    pp_to(sb, vec_nth(ent, 1), col + 1 + (int)(sb->len - kstart), width, depth + 1);
                }
                sb_putc(sb, '}');
                return;
            }
            /* sorted set: fall through to the fill layout below */
            /* FALLTHROUGH */
        case CLOVE_VECTOR: case CLOVE_SET: case CLOVE_LIST: case CLOVE_LAZY: {
            /* fill layout: pack elements, breaking the line only before an
             * element whose flat form would overflow — scalars stay dense,
             * oversized children break internally via recursion */
            bool is_vec = v->tag == CLOVE_VECTOR;
            bool is_set = v->tag == CLOVE_SET || v->tag == CLOVE_SORTED;
            Clove *e = NIL; size_t vn = 0, vi = 0;
            if (is_vec) vn = vec_len(v);
            else if (v->tag == CLOVE_SORTED) e = sorted_entry_list(v);
            else if (v->tag == CLOVE_LAZY) { e = seq1(v); if (e == NIL) return; }
            else { e = to_seq(v); if (e == NIL) return; }
            sb->len = start;
            sb_puts(sb, is_set ? "#{" : is_vec ? "[" : "(");
            int icol = col + (is_set ? 2 : 1);
            bool first = true;
            for (;;) {
                Clove *elem;
                if (is_vec) {
                    if (vi >= vn) break;
                    elem = vec_nth(v, vi++);
                } else {
                    if (e == NIL || e->tag != CLOVE_LIST) break;
                    elem = e->as.cons.head;
                    Clove *t = e->as.cons.tail;
                    if (t != NIL && t->tag != CLOVE_LIST) t = to_seq(t);  /* lazy tails */
                    e = t;
                }
                if (plen >= 0 && cnt++ >= plen) { if (!first) sb_putc(sb, ' '); sb_puts(sb, "..."); break; }
                size_t m = sb->len;                 /* measure the flat form */
                print_to(sb, elem, true);
                int elen = (int)(sb->len - m);
                sb->len = m;
                int cur = pp_cur_col(sb);
                if (!first && cur + 1 + elen > width) { sb_putc(sb, '\n'); pp_spaces(sb, icol); cur = icol; }
                else if (!first) { sb_putc(sb, ' '); cur++; }
                pp_to(sb, elem, cur, width, depth + 1);
                first = false;
            }
            sb_putc(sb, is_set ? '}' : is_vec ? ']' : ')');
            return;
        }
        default: return;   /* atoms (long strings, ratios, ...) stay flat */
    }
}

/* Width of the attached terminal, for the REPL's break-or-fit decision. */
static int term_width(void) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
        int w = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        if (w > 20) return w;
    }
#else
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 20) return ws.ws_col;
#endif
    const char *c = getenv("COLUMNS");
    if (c) { int n = atoi(c); if (n > 20) return n; }
    return 100;
}

/* Levenshtein distance, capped — for "did you mean" suggestions. */
static int lev(const char *a, const char *b, int cap) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la - lb > cap || lb - la > cap) return cap + 1;
    int prev[64], cur[64];
    if (lb >= 63) return cap + 1;
    for (int j = 0; j <= lb; j++) prev[j] = j;
    for (int i = 1; i <= la; i++) {
        cur[0] = i;
        int rowmin = cur[0];
        for (int j = 1; j <= lb; j++) {
            int c = prev[j - 1] + (a[i - 1] != b[j - 1]);
            int d = (prev[j] < cur[j - 1] ? prev[j] : cur[j - 1]) + 1;
            cur[j] = c < d ? c : d;
            if (cur[j] < rowmin) rowmin = cur[j];
        }
        if (rowmin > cap) return cap + 1;
        memcpy(prev, cur, sizeof(int) * (size_t)(lb + 1));
    }
    return prev[lb];
}

static const char *suggest(const char *token) {
    if (!gc_n_root_envs) return NULL;
    const char *best = NULL;
    size_t tlen = strlen(token), bestlen = 0;
    int maxd = tlen <= 3 ? 1 : 2;   /* short typos: only 1 edit away is credible */
    int bestd = maxd + 1, bestpre = -1;
    for (Binding *b = gc_root_envs[0]->bindings; b; b = b->next) {
        if (strstr(b->name, "**") || !strncmp(b->name, "clove/", 6)) continue;
        int d = lev(token, b->name, maxd);
        if (d > maxd) continue;
        size_t blen = strlen(b->name);
        /* prefix containment breaks ties: `incc` names `inc` over `inc'` */
        size_t pre = 0;
        while (token[pre] && b->name[pre] && token[pre] == b->name[pre]) pre++;
        int contained = (pre == blen || pre == tlen);
        if (d < bestd ||
            (d == bestd && (contained > bestpre ||
                            (contained == bestpre && blen < bestlen)))) {
            bestd = d; best = b->name; bestlen = blen; bestpre = contained;
        }
    }
    return best;
}

/* When an unresolved symbol is ns-qualified and that namespace's source file
 * exists on *load-path*, the fix is a require, not a spelling change. */
static char req_hint_buf[128];
static const char *require_hint(const char *token) {
    const char *slash = strrchr(token, '/');
    if (!slash || slash == token) return NULL;
    size_t nlen = (size_t)(slash - token);
    if (nlen >= sizeof req_hint_buf || !gc_n_root_envs) return NULL;
    memcpy(req_hint_buf, token, nlen);
    req_hint_buf[nlen] = '\0';
    char rel[160];   /* ns → path munge: . → /, - → _ */
    if (nlen >= sizeof rel) return NULL;
    for (size_t i = 0; i < nlen; i++)
        rel[i] = token[i] == '.' ? '/' : token[i] == '-' ? '_' : token[i];
    rel[nlen] = '\0';
    Binding *b = root_find(gc_root_envs[0], intern("*load-path*", 11), NULL, false);
    if (!b || b->value == NIL || b->value->tag != CLOVE_VECTOR) return NULL;
    Clove *lp = b->value;
    for (size_t i = 0; i < vec_len(lp); i++) {
        Clove *d = vec_nth(lp, i);
        if (d == NIL || d->tag != CLOVE_STRING) continue;
        static const char *ext[2] = { "clj", "cljc" };
        for (int k = 0; k < 2; k++) {
            char path[512];
            snprintf(path, sizeof path, "%s/%s.%s", d->as.str, rel, ext[k]);
            FILE *f = fopen(path, "r");
            if (f) { fclose(f); return req_hint_buf; }
        }
    }
    return NULL;
}

static bool term_utf8(void) {
    const char *l = getenv("LC_ALL");
    if (!l || !*l) l = getenv("LC_CTYPE");
    if (!l || !*l) l = getenv("LANG");
    return l && (strstr(l, "UTF-8") || strstr(l, "utf8") || strstr(l, "UTF8"));
}

/* Top-level (uncaught) error report, Elm-style: header, message, the
 * offending source line with a caret, a suggestion, then the trace. */
static void print_error(void) {
    bool color = isatty(fileno(stderr));
    bool u8 = term_utf8();
    const char *DASH  = u8 ? "\u2500" : "-";   /* ─ */
    const char *GUT   = u8 ? "\u2502" : "|";   /* │ */
    const char *CARET = u8 ? "\u2594" : "^";   /* ▔ */
    const char *RED = color ? "\033[31;1m" : "";
    const char *CYN = color ? "\033[36m" : "";
    const char *YEL = color ? "\033[33m" : "";
    const char *DIM = color ? "\033[2m" : "";
    const char *OFF = color ? "\033[0m" : "";

    fprintf(CERR, "%s%s%s ERROR ", RED, DASH, DASH);
    int pad = 58 - (int)(err_src_name ? strlen(err_src_name) : 0);
    for (int i = 0; i < pad; i++) fputs(DASH, CERR);
    fprintf(CERR, " %s%s\n\n", err_src_name ? err_src_name : "", OFF);

    if (cur_exc) {
        SBuf sb = {0};
        print_to(&sb, cur_exc, true);
        fputs("Uncaught exception: ", CERR);
        if (sb.data) { fwrite(sb.data, 1, sb.len, CERR); free(sb.data); }
        fputc('\n', CERR);
        cur_exc = NULL;
    } else {
        fprintf(CERR, "%s\n", err_msg);
    }

    /* the offending source line, caret under the token when findable —
     * only when the innermost located frame is IN the displayed source
     * (a frame from a loaded file would caret the wrong text) */
    if (err_line > 0 && err_src_text &&
        (!err_file[0] || (err_src_name && strcmp(err_file, err_src_name) == 0))) {
        const char *p = err_src_text;
        for (long long l = 1; l < err_line && p; l++) {
            p = strchr(p, '\n');
            if (p) p++;
        }
        if (p) {
            const char *e = strchr(p, '\n');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            fprintf(CERR, "\n%s%4lld %s%s ", CYN, err_line, GUT, OFF);
            fwrite(p, 1, len, CERR);
            fputc('\n', CERR);
            const char *hit = NULL;
            size_t hitlen = 1;
            if (err_token) {   /* precise: the named token, searched from the form's col */
                const char *from = (err_col > 0 && (size_t)err_col <= len)
                    ? p + err_col - 1 : p;
                hit = strstr(from, err_token);
                if (!hit || (e && hit >= e)) hit = strstr(p, err_token);
                if (hit && e && hit >= e) hit = NULL;
                if (hit) hitlen = strlen(err_token);
            }
            if (!hit && err_col > 0 && (size_t)err_col <= len) {
                hit = p + err_col - 1;   /* fallback: the form's opening paren */
                hitlen = 1;
            }
            if (hit) {
                fprintf(CERR, "     %s%s ", CYN, GUT);
                for (const char *c = p; c < hit; c++)
                    fputc(*c == '\t' ? '\t' : ' ', CERR);
                fprintf(CERR, "%s", RED);
                for (size_t i = 0; i < hitlen; i++) fputs(CARET, CERR);
                fprintf(CERR, "%s\n", OFF);
            }
        }
    }

    if (err_token) {
        const char *ns = require_hint(err_token);
        if (ns)
            fprintf(CERR, "\n%sNamespace %s`%s`%s is on the load path but not loaded"
                          " %s\u2014 try %s(require '%s)%s first.%s\n",
                    YEL, OFF, ns, YEL, YEL, OFF, ns, YEL, OFF);
        else {
            const char *sug = suggest(err_token);
            if (sug) fprintf(CERR, "\n%sDid you mean %s`%s`%s?%s\n", YEL, OFF, sug, YEL, OFF);
        }
        err_token = NULL;
    }

    if (err_trace[0]) fprintf(CERR, "\n%s%s%s", DIM, err_trace, OFF);
    err_top = NULL;  /* hygiene: no handler frames survive a top-level unwind */
}

/* ───── Primitives ───────────────────────────────────────────────────── */

/* Arithmetic fold with Clojure semantics:
 *   - ints stay ints; any double promotes the whole result
 *   - unary: (- x) negates, (/ x) reciprocates
 *   - exact (non-float) division always takes the ratio path, so
 *     (/ 1 3) is the Ratio 1/3, like real Clojure */
/* ───── Arbitrary-precision integers ─────────────────────────────────────
 * Sign-magnitude, base-2^32 little-endian limbs. The big_* helpers below are
 * exact integer arithmetic over INT and BIGINT operands alike, and their
 * results are the compact form: big_norm demotes to CLOVE_INT whenever the
 * value fits. That is what ratio/BigDecimal internals and +' -' *' overflow
 * want. User-visible BigInt results (a BigInt operand, a whole ratio result,
 * 1N, bigint) go through to_bigint, which keeps the BigInt type at any size.
 * Local Clove* are GC roots (conservative C-stack scan), so no manual rooting
 * is needed; malloc'd limb arrays are owned by their cell and freed in the GC
 * sweep. */
static uint32_t *umalloc(uint32_t n) { return xmalloc(sizeof(uint32_t) * (n ? n : 1)); }

typedef struct { int sign; uint32_t n; const uint32_t *mag; } BigView;

/* View any integer (CLOVE_INT or CLOVE_BIGINT) as sign + magnitude limbs. For an
 * int64 the up-to-2 limbs land in the caller's scratch. sign==0 means zero. */
static void big_view(Clove *v, BigView *bv, uint32_t scratch[2]) {
    if (v->tag == CLOVE_BIGINT) {
        bv->sign = v->as.big.sign; bv->n = v->as.big.n; bv->mag = v->as.big.mag; return;
    }
    int64_t x = v->as.i;
    uint64_t u = x < 0 ? (uint64_t)(-(x + 1)) + 1 : (uint64_t)x;   /* INT64_MIN-safe */
    bv->sign = x < 0 ? -1 : (x ? 1 : 0);
    scratch[0] = (uint32_t)u; scratch[1] = (uint32_t)(u >> 32);
    bv->n = scratch[1] ? 2 : (scratch[0] ? 1 : 0);
    bv->mag = scratch;
}

/* Wrap sign + freshly malloc'd magnitude (n limbs, ownership taken) as a value,
 * trimming leading zero limbs and demoting to CLOVE_INT when it fits. */
static Clove *big_norm(int sign, uint32_t *mag, uint32_t n) {
    while (n > 0 && mag[n - 1] == 0) n--;
    if (n == 0) { free(mag); return mk_int(0); }
    if (n <= 2) {
        uint64_t u = mag[0] | (n == 2 ? ((uint64_t)mag[1] << 32) : 0);
        if (u <= (uint64_t)INT64_MAX) { free(mag); return mk_int(sign < 0 ? -(int64_t)u : (int64_t)u); }
        if (sign < 0 && u == (uint64_t)INT64_MAX + 1) { free(mag); return mk_int(INT64_MIN); }
    }
    Clove *v = alloc(CLOVE_BIGINT);
    v->as.big.sign = sign < 0 ? -1 : 1; v->as.big.n = n; v->as.big.mag = mag;
    return v;
}

/* An exact integer (INT or BIGINT) as a BigInt cell, whatever its magnitude:
 * the sticky result type of BigInt arithmetic, (bigint x), and 1N. */
static Clove *to_bigint(Clove *v) {
    if (v->tag == CLOVE_BIGINT) return v;
    uint32_t s[2]; BigView bv; big_view(v, &bv, s);
    uint32_t *m = umalloc(bv.n);
    m[0] = 0; memcpy(m, bv.mag, bv.n * 4);
    Clove *b = alloc(CLOVE_BIGINT);
    b->as.big.sign = bv.sign; b->as.big.n = bv.n; b->as.big.mag = m;
    return b;
}

static int umag_cmp(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb) {
    if (na != nb) return na < nb ? -1 : 1;
    for (uint32_t i = na; i-- > 0; ) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
static uint32_t umag_add(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb, uint32_t *out) {
    if (na < nb) { const uint32_t *t = a; a = b; b = t; uint32_t k = na; na = nb; nb = k; }
    uint64_t carry = 0; uint32_t i;
    for (i = 0; i < nb; i++) { uint64_t s = (uint64_t)a[i] + b[i] + carry; out[i] = (uint32_t)s; carry = s >> 32; }
    for (; i < na; i++) { uint64_t s = (uint64_t)a[i] + carry; out[i] = (uint32_t)s; carry = s >> 32; }
    if (carry) out[i++] = (uint32_t)carry;
    return i;
}
static uint32_t umag_sub(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb, uint32_t *out) {
    int64_t borrow = 0; uint32_t i;            /* requires a >= b */
    for (i = 0; i < nb; i++) { int64_t d = (int64_t)a[i] - b[i] - borrow; borrow = d < 0; if (d < 0) d += (int64_t)1 << 32; out[i] = (uint32_t)d; }
    for (; i < na; i++) { int64_t d = (int64_t)a[i] - borrow; borrow = d < 0; if (d < 0) d += (int64_t)1 << 32; out[i] = (uint32_t)d; }
    return na;
}
static uint32_t umag_mul(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb, uint32_t *out) {
    for (uint32_t i = 0; i < na + nb; i++) out[i] = 0;
    for (uint32_t i = 0; i < na; i++) {
        uint64_t carry = 0;
        for (uint32_t j = 0; j < nb; j++) { uint64_t s = (uint64_t)a[i] * b[j] + out[i + j] + carry; out[i + j] = (uint32_t)s; carry = s >> 32; }
        out[i + nb] += (uint32_t)carry;
    }
    return na + nb;
}

static Clove *big_addsub(Clove *A, Clove *B, int sub) {
    uint32_t sa[2], sb[2]; BigView a, b; big_view(A, &a, sa); big_view(B, &b, sb);
    int bsign = sub ? -b.sign : b.sign;
    if (a.sign == 0) { if (bsign == 0) return mk_int(0); uint32_t *m = umalloc(b.n); memcpy(m, b.mag, b.n * 4); return big_norm(bsign, m, b.n); }
    if (bsign == 0) { uint32_t *m = umalloc(a.n); memcpy(m, a.mag, a.n * 4); return big_norm(a.sign, m, a.n); }
    if (a.sign == bsign) { uint32_t cap = (a.n > b.n ? a.n : b.n) + 1; uint32_t *out = umalloc(cap); uint32_t n = umag_add(a.mag, a.n, b.mag, b.n, out); return big_norm(a.sign, out, n); }
    int c = umag_cmp(a.mag, a.n, b.mag, b.n);
    if (c == 0) return mk_int(0);
    uint32_t cap = a.n > b.n ? a.n : b.n; uint32_t *out = umalloc(cap);
    if (c > 0) return big_norm(a.sign, out, umag_sub(a.mag, a.n, b.mag, b.n, out));
    return big_norm(bsign, out, umag_sub(b.mag, b.n, a.mag, a.n, out));
}
static Clove *big_mul(Clove *A, Clove *B) {
    uint32_t sa[2], sb[2]; BigView a, b; big_view(A, &a, sa); big_view(B, &b, sb);
    if (a.sign == 0 || b.sign == 0) return mk_int(0);
    uint32_t *out = umalloc(a.n + b.n); uint32_t n = umag_mul(a.mag, a.n, b.mag, b.n, out);
    return big_norm(a.sign * b.sign, out, n);
}
static int big_cmp(Clove *A, Clove *B) {
    uint32_t sa[2], sb[2]; BigView a, b; big_view(A, &a, sa); big_view(B, &b, sb);
    if (a.sign != b.sign) return a.sign < b.sign ? -1 : 1;
    if (a.sign == 0) return 0;
    int c = umag_cmp(a.mag, a.n, b.mag, b.n);
    return a.sign < 0 ? -c : c;
}

static uint32_t udiv_small_inplace(uint32_t *d, uint32_t n, uint32_t div);
/* Magnitude division, Knuth's algorithm D (TAOCP 4.3.1, as in Hacker's
 * Delight divmnu): a / b into q (na-nb+1 limbs) and r (nb limbs). Needs
 * na >= nb >= 1 and a nonzero top limb in b. */
static void umag_divmod(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb,
                        uint32_t *q, uint32_t *r) {
    if (nb == 1) {
        memcpy(q, a, na * 4);
        r[0] = udiv_small_inplace(q, na, b[0]);
        return;
    }
    int s = __builtin_clz(b[nb - 1]);          /* normalize: top bit of b set */
    uint32_t *bn = umalloc(nb), *un = umalloc(na + 1);
    for (uint32_t i = nb - 1; i > 0; i--) bn[i] = (b[i] << s) | (uint32_t)((uint64_t)b[i - 1] >> (32 - s));
    bn[0] = b[0] << s;
    un[na] = (uint32_t)((uint64_t)a[na - 1] >> (32 - s));
    for (uint32_t i = na - 1; i > 0; i--) un[i] = (a[i] << s) | (uint32_t)((uint64_t)a[i - 1] >> (32 - s));
    un[0] = a[0] << s;
    for (uint32_t j = na - nb + 1; j-- > 0; ) {
        uint64_t num = ((uint64_t)un[j + nb] << 32) | un[j + nb - 1];
        uint64_t qhat = num / bn[nb - 1], rhat = num % bn[nb - 1];
        while (qhat >> 32 || qhat * bn[nb - 2] > ((rhat << 32) | un[j + nb - 2])) {
            qhat--; rhat += bn[nb - 1];
            if (rhat >> 32) break;
        }
        int64_t k = 0, t;                       /* un[j..j+nb] -= qhat * bn */
        for (uint32_t i = 0; i < nb; i++) {
            uint64_t p = qhat * bn[i];
            t = (int64_t)un[i + j] - k - (int64_t)(p & 0xFFFFFFFFu);
            un[i + j] = (uint32_t)t;
            k = (int64_t)(p >> 32) - (t >> 32);
        }
        t = (int64_t)un[j + nb] - k; un[j + nb] = (uint32_t)t;
        q[j] = (uint32_t)qhat;
        if (t < 0) {                            /* qhat was one too big: add back */
            q[j]--;
            uint64_t c = 0;
            for (uint32_t i = 0; i < nb; i++) { c += (uint64_t)un[i + j] + bn[i]; un[i + j] = (uint32_t)c; c >>= 32; }
            un[j + nb] += (uint32_t)c;
        }
    }
    for (uint32_t i = 0; i + 1 < nb; i++) r[i] = (un[i] >> s) | (uint32_t)((uint64_t)un[i + 1] << (32 - s));
    r[nb - 1] = un[nb - 1] >> s;
    free(bn); free(un);
}

/* Truncating divmod (quot toward zero, rem takes the dividend's sign). */
static void big_divmod(Clove *A, Clove *B, Clove **Q, Clove **R) {
    uint32_t sa[2], sb[2]; BigView a, b; big_view(A, &a, sa); big_view(B, &b, sb);
    if (b.sign == 0) clove_error_cls("ArithmeticException", "Divide by zero");
    if (a.sign == 0 || umag_cmp(a.mag, a.n, b.mag, b.n) < 0) {
        if (Q) *Q = mk_int(0);
        if (R) { uint32_t *m = umalloc(a.n ? a.n : 1); memcpy(m, a.mag, a.n * 4); *R = big_norm(a.sign, m, a.n); }
        return;
    }
    uint32_t qn = a.n - b.n + 1;
    uint32_t *q = umalloc(qn), *r = umalloc(b.n);
    umag_divmod(a.mag, a.n, b.mag, b.n, q, r);
    if (Q) *Q = big_norm(a.sign * b.sign, q, qn); else free(q);
    if (R) *R = big_norm(a.sign, r, b.n); else free(r);
}
static Clove *big_abs(Clove *A) {
    if (A->tag == CLOVE_INT) return A->as.i < 0 ? big_addsub(mk_int(0), A, 1) : A;
    uint32_t *m = umalloc(A->as.big.n); memcpy(m, A->as.big.mag, A->as.big.n * 4);
    return big_norm(1, m, A->as.big.n);
}
static bool big_is_zero(Clove *A) {
    return A->tag == CLOVE_INT ? A->as.i == 0 : A->as.big.sign == 0;
}
static Clove *big_gcd(Clove *A, Clove *B) {
    Clove *a = big_abs(A), *b = big_abs(B);
    while (!big_is_zero(b)) { Clove *r; big_divmod(a, b, NULL, &r); a = b; b = r; }
    return a;
}
static double big_to_double(Clove *v) {
    if (v->tag == CLOVE_INT) return (double)v->as.i;
    double d = 0; for (uint32_t i = v->as.big.n; i-- > 0; ) d = d * 4294967296.0 + v->as.big.mag[i];
    return v->as.big.sign < 0 ? -d : d;
}
static uint32_t udiv_small_inplace(uint32_t *d, uint32_t n, uint32_t div) {
    uint64_t rem = 0;
    for (uint32_t i = n; i-- > 0; ) { uint64_t cur = (rem << 32) | d[i]; d[i] = (uint32_t)(cur / div); rem = cur % div; }
    return (uint32_t)rem;
}
/* Decimal text (with sign). Caller frees. */
static char *big_to_decimal(Clove *v) {
    if (v->tag == CLOVE_INT) { char *b = xmalloc(24); snprintf(b, 24, "%lld", (long long)v->as.i); return b; }
    if (v->as.big.sign == 0) { char *b = xmalloc(2); b[0] = '0'; b[1] = 0; return b; }   /* 0N */
    uint32_t n = v->as.big.n, tn = n; uint32_t *t = umalloc(n); memcpy(t, v->as.big.mag, n * 4);
    /* each chunk holds 9 decimal digits (~29.9 bits) vs 32 bits per limb */
    uint32_t *chunks = xmalloc(sizeof(uint32_t) * ((size_t)n * 32 / 29 + 2)); size_t nc = 0;
    while (tn > 0) { uint32_t r = udiv_small_inplace(t, tn, 1000000000u); while (tn > 0 && t[tn - 1] == 0) tn--; chunks[nc++] = r; }
    free(t);
    size_t cap = nc * 9 + 4; char *buf = xmalloc(cap); size_t p = 0;
    if (v->as.big.sign < 0) buf[p++] = '-';
    p += (size_t)snprintf(buf + p, cap - p, "%u", chunks[nc - 1]);
    for (size_t i = nc - 1; i-- > 0; ) p += (size_t)snprintf(buf + p, cap - p, "%09u", chunks[i]);
    buf[p] = 0; free(chunks); return buf;
}
/* Parse a decimal integer (optional sign, then digits) into INT or BIGINT.
 * Stops at the first non-digit; callers check the token is all digits. Nine
 * digits per multiply-add step. */
static Clove *big_from_decimal(const char *s) {
    int sign = 1; if (*s == '+') s++; else if (*s == '-') { sign = -1; s++; }
    size_t nd = 0; while (s[nd] >= '0' && s[nd] <= '9') nd++;
    uint32_t *m = umalloc((uint32_t)(nd / 9 + 2)), n = 0;
    for (size_t i = 0, len = nd % 9 ? nd % 9 : 9; i < nd; i += len, len = 9) {
        uint32_t mul = 1, add = 0;
        for (size_t k = 0; k < len; k++) { mul *= 10; add = add * 10 + (uint32_t)(s[i + k] - '0'); }
        uint64_t c = add;
        for (uint32_t j = 0; j < n; j++) { c += (uint64_t)m[j] * mul; m[j] = (uint32_t)c; c >>= 32; }
        if (c) m[n++] = (uint32_t)c;
    }
    return big_norm(sign, m, n);
}

/* ───── Exact rationals ──────────────────────────────────────────────── */
static Clove *pow10_big(int64_t k);
static int num_cmp(Clove *a, Clove *b);
/* A BIGDEC u*10^-s reads as the (unreduced) fraction u*10^max(0,-s) / 10^max(0,s),
 * so exact comparison and ratio arithmetic need no separate decimal path. */
static Clove *rat_num(Clove *v) {
    if (v->tag == CLOVE_RATIO) return v->as.ratio.num;
    if (v->tag == CLOVE_BIGDEC)
        return v->as.bigdec.s < 0 ? big_mul(v->as.bigdec.u, pow10_big(-v->as.bigdec.s)) : v->as.bigdec.u;
    return v;
}
static Clove *rat_den(Clove *v) {
    if (v->tag == CLOVE_RATIO) return v->as.ratio.den;
    if (v->tag == CLOVE_BIGDEC && v->as.bigdec.s > 0) return pow10_big(v->as.bigdec.s);
    return mk_int(1);
}

/* Build a reduced rational from num/den (each INT or BIGINT): force den>0,
 * divide out the gcd, and demote to an integer when den becomes 1. */
static Clove *make_ratio(Clove *num, Clove *den) {
    num = int_demote(num); den = int_demote(den);   /* parts are plain integers */
    if (big_is_zero(den)) clove_error_cls("ArithmeticException", "Divide by zero");
    if (big_cmp(den, mk_int(0)) < 0) { num = big_addsub(mk_int(0), num, 1); den = big_addsub(mk_int(0), den, 1); }
    if (big_is_zero(num)) return mk_int(0);
    Clove *g = big_gcd(num, den);
    if (!(g->tag == CLOVE_INT && g->as.i == 1)) {
        Clove *qn, *qd; big_divmod(num, g, &qn, NULL); big_divmod(den, g, &qd, NULL);
        num = qn; den = qd;
    }
    if (den->tag == CLOVE_INT && den->as.i == 1) return num;
    Clove *r = alloc(CLOVE_RATIO);
    r->as.ratio.num = num; r->as.ratio.den = den;
    return r;
}
/* Java's Ratio.doubleValue(): the quotient rounded to 16 significant decimal
 * digits (MathContext.DECIMAL64, HALF_EVEN) and THEN to the nearest double --
 * not the correctly rounded quotient. The two differ in the last bit for some
 * ratios, and (/ 1.5 8/2181825) has to print what the JVM prints. */
static double ratio_to_double(Clove *v) {
    Clove *an = big_abs(v->as.ratio.num), *ad = big_abs(v->as.ratio.den);
    bool neg = (big_cmp(v->as.ratio.num, mk_int(0)) < 0) != (big_cmp(v->as.ratio.den, mk_int(0)) < 0);
    char *sn = big_to_decimal(an), *sd = big_to_decimal(ad);
    /* scale so the integer quotient has 16 digits (17 before the retry) */
    int64_t k = 16 - ((int64_t)strlen(sn) - (int64_t)strlen(sd));
    free(sn); free(sd);
    Clove *q, *r, *D, *lim = pow10_big(16);
    for (;;) {
        Clove *N = k > 0 ? big_mul(an, pow10_big(k)) : an;
        D = k < 0 ? big_mul(ad, pow10_big(-k)) : ad;
        big_divmod(N, D, &q, &r);
        if (big_cmp(q, lim) < 0) break;
        k--;
    }
    int c = big_cmp(big_addsub(r, r, 0), D);          /* remainder vs half */
    if (c > 0 || (c == 0 && q->tag == CLOVE_INT && (q->as.i & 1)))
        q = big_addsub(q, mk_int(1), 0);
    char *sq = big_to_decimal(q);
    char buf[80];
    snprintf(buf, sizeof buf, "%s%se%lld", neg ? "-" : "", sq, (long long)-k);
    free(sq);
    return strtod(buf, NULL);
}

/* ───── java.math.BigDecimal ─────────────────────────────────────────────
 * unscaled * 10^-scale, unscaled an INT or BIGINT. Arithmetic is exact and
 * follows Java's scale rules: + and - take the larger scale, * adds scales,
 * and / is Java's exact divide -- the quotient at the smallest scale >= the
 * preferred scale (dividend.scale - divisor.scale) that represents it, or an
 * ArithmeticException when the expansion does not terminate (1M/3M). */
static Clove *mk_bigdec(Clove *u, int64_t s) {
    u = int_demote(u);                     /* (bigdec 1N): no BigInt-ness inside */
    Clove *d = alloc(CLOVE_BIGDEC);
    d->as.bigdec.u = u; d->as.bigdec.s = s;
    return d;
}
static Clove *pow10_big(int64_t k) {          /* 10^k, k >= 0, by squaring */
    Clove *r = mk_int(1), *b = mk_int(10);
    for (; k > 0; k >>= 1) {
        if (k & 1) r = big_mul(r, b);
        if (k > 1) b = big_mul(b, b);
    }
    return r;
}
/* the unscaled value of x re-expressed at scale s (s >= x's scale) */
static Clove *bd_unscaled_at(Clove *x, int64_t s) {
    return s == x->as.bigdec.s ? x->as.bigdec.u : big_mul(x->as.bigdec.u, pow10_big(s - x->as.bigdec.s));
}
/* Exact num/den * 10^-pref as a decimal at the smallest scale >= pref. With
 * num/den reduced, den must be 2^a 5^b, and k = max(a,b) extra digits make it
 * exact; anything else never terminates. */
static Clove *bd_exact_quot(Clove *num, Clove *den, int64_t pref) {
    if (big_is_zero(den)) clove_error_cls("ArithmeticException", "Divide by zero");
    if (big_cmp(den, mk_int(0)) < 0) { num = big_addsub(mk_int(0), num, 1); den = big_addsub(mk_int(0), den, 1); }
    if (big_is_zero(num)) return mk_bigdec(mk_int(0), pref);
    Clove *g = big_gcd(num, den);
    if (!(g->tag == CLOVE_INT && g->as.i == 1)) {
        Clove *qn, *qd; big_divmod(num, g, &qn, NULL); big_divmod(den, g, &qd, NULL);
        num = qn; den = qd;
    }
    int64_t twos = 0, fives = 0;
    Clove *d = den, *q, *r;
    for (;;) { big_divmod(d, mk_int(2), &q, &r); if (!big_is_zero(r)) break; d = q; twos++; }
    for (;;) { big_divmod(d, mk_int(5), &q, &r); if (!big_is_zero(r)) break; d = q; fives++; }
    if (!(d->tag == CLOVE_INT && d->as.i == 1))
        clove_error("Non-terminating decimal expansion; no exact representable decimal result.");
    int64_t k = twos > fives ? twos : fives;
    Clove *mult; big_divmod(pow10_big(k), den, &mult, NULL);   /* 10^k / den, exact */
    return mk_bigdec(big_mul(num, mult), k + pref);
}
/* any exact number -> BIGDEC: integers at scale 0, ratios by exact division */
static Clove *to_bigdec(Clove *v) {
    if (v->tag == CLOVE_BIGDEC) return v;
    if (v->tag == CLOVE_RATIO) return bd_exact_quot(v->as.ratio.num, v->as.ratio.den, 0);
    return mk_bigdec(v, 0);
}
/* *math-context* (with-precision): {:clove/type :MathContext :precision p};
 * returns p, or 0 when unbound / unlimited. Rounding is HALF_UP. */
static Binding *g_mc_b;
static Clove *bd_round_half_up(Clove *v, int64_t n);
static int64_t bd_mc_precision(void) {
    if (!g_mc_b && gc_root_envs[0])
        g_mc_b = root_find(env_root(gc_root_envs[0]), intern("*math-context*", 14), NULL, false);
    Clove *mc = g_mc_b ? g_mc_b->value : NIL, *p;
    if (mc == NIL || mc->tag != CLOVE_MAP) return 0;
    if (!map_find(mc, mk_kw(intern("precision", 9)), &p) || p == NIL || p->tag != CLOVE_INT) return 0;
    return p->as.i > 0 ? p->as.i : 0;
}
static int64_t big_ndigits(Clove *u) {
    char *d = big_to_decimal(u);
    int64_t n = (int64_t)strlen(d) - (d[0] == '-');
    free(d);
    return n;
}
/* round to p significant digits, HALF_UP (Java's BigDecimal.round(mc)) */
static Clove *bd_round_sig(Clove *v, int64_t p) {
    if (p <= 0 || big_is_zero(v->as.bigdec.u)) return v;
    int64_t nd = big_ndigits(v->as.bigdec.u);
    if (nd <= p) return v;
    Clove *r = bd_round_half_up(v, v->as.bigdec.s - (nd - p));
    if (big_ndigits(r->as.bigdec.u) > p) {          /* 9.99 -> 10.0: drop the carry zero */
        Clove *q; big_divmod(r->as.bigdec.u, mk_int(10), &q, NULL);
        r = mk_bigdec(q, r->as.bigdec.s - 1);
    }
    return r;
}
/* a / b under precision p: p significant digits HALF_UP, then trailing zeros
 * stripped down to the preferred scale (exact results come out exact). */
static Clove *bd_div_mc(Clove *a, Clove *b, int64_t p) {
    Clove *ua = a->as.bigdec.u, *ub = b->as.bigdec.u;
    int64_t pref = a->as.bigdec.s - b->as.bigdec.s;
    if (big_is_zero(ub)) clove_error_cls("ArithmeticException", "Division by zero");
    if (big_is_zero(ua)) return mk_bigdec(mk_int(0), pref);
    bool neg = (big_cmp(ua, mk_int(0)) < 0) != (big_cmp(ub, mk_int(0)) < 0);
    ua = big_abs(ua); ub = big_abs(ub);
    int64_t sc = p - (big_ndigits(ua) - big_ndigits(ub) - pref) - 1;
    Clove *q = NULL;
    for (int tries = 0; tries < 3; tries++) {
        int64_t k = sc - pref;          /* value * 10^sc = ua * 10^k / ub */
        Clove *n2 = ua, *d2 = ub;
        if (k >= 0) n2 = big_mul(ua, pow10_big(k)); else d2 = big_mul(ub, pow10_big(-k));
        Clove *r;
        big_divmod(n2, d2, &q, &r);
        if (big_cmp(big_mul(r, mk_int(2)), d2) >= 0) q = big_addsub(q, mk_int(1), 0);
        int64_t nd = big_ndigits(q);
        if (nd > p) { sc--; continue; }
        if (nd < p) { sc++; continue; }
        break;
    }
    while (sc > pref) {
        Clove *qq, *rr; big_divmod(q, mk_int(10), &qq, &rr);
        if (!big_is_zero(rr)) break;
        q = qq; sc--;
    }
    if (neg) q = big_addsub(mk_int(0), q, 1);
    return mk_bigdec(q, sc);
}
static Clove *bd_div(Clove *a, Clove *b) {
    a = to_bigdec(a); b = to_bigdec(b);
    int64_t p = bd_mc_precision();
    if (p) return bd_div_mc(a, b, p);
    return bd_exact_quot(a->as.bigdec.u, b->as.bigdec.u, a->as.bigdec.s - b->as.bigdec.s);
}
/* "1.50", "-2.5e3", "+.5": Java's BigDecimal(String) grammar; NULL if malformed */
static Clove *bd_parse(const char *t, size_t n) {
    size_t i = 0; bool neg = false;
    if (i < n && (t[i] == '+' || t[i] == '-')) neg = t[i++] == '-';
    char *digs = xmalloc(n + 2); size_t nd = 0; int64_t frac = 0; bool dot = false, any = false;
    for (; i < n; i++) {
        char c = t[i];
        if (c >= '0' && c <= '9') { digs[nd++] = c; any = true; if (dot) frac++; }
        else if (c == '.' && !dot) dot = true;
        else break;
    }
    int64_t expo = 0;
    if (any && i < n && (t[i] == 'e' || t[i] == 'E')) {
        i++; bool eneg = false, edig = false;
        if (i < n && (t[i] == '+' || t[i] == '-')) eneg = t[i++] == '-';
        for (; i < n && t[i] >= '0' && t[i] <= '9'; i++) {
            if (expo > 100000000) { free(digs); clove_error("BigDecimal: exponent out of range"); }
            expo = expo * 10 + (t[i] - '0'); edig = true;
        }
        if (!edig) any = false;
        if (eneg) expo = -expo;
    }
    if (!any || i != n) { free(digs); return NULL; }
    digs[nd] = '\0';
    Clove *u = big_from_decimal(digs);
    free(digs);
    if (neg) u = big_addsub(mk_int(0), u, 1);
    return mk_bigdec(u, frac - expo);
}
/* Java's BigDecimal.toString: plain when scale >= 0 and the adjusted exponent
 * >= -6, otherwise one digit, a point, and E+n/E-n (so 1E+3M stays 1E+3). */
static void bd_print(SBuf *sb, Clove *v) {
    Clove *u = v->as.bigdec.u; int64_t s = v->as.bigdec.s;
    char *ds = big_to_decimal(u), *p = ds;
    if (*p == '-') { sb_putc(sb, '-'); p++; }
    int64_t nd = (int64_t)strlen(p), adj = nd - 1 - s;
    if (s >= 0 && adj >= -6) {
        if (s == 0) sb_puts(sb, p);
        else if (nd > s) {
            for (int64_t i = 0; i < nd - s; i++) sb_putc(sb, p[i]);
            sb_putc(sb, '.'); sb_puts(sb, p + (nd - s));
        } else {
            sb_puts(sb, "0.");
            for (int64_t i = 0; i < s - nd; i++) sb_putc(sb, '0');
            sb_puts(sb, p);
        }
    } else {
        sb_putc(sb, p[0]);
        if (nd > 1) { sb_putc(sb, '.'); sb_puts(sb, p + 1); }
        char e[32]; snprintf(e, sizeof e, "E%c%lld", adj < 0 ? '-' : '+', (long long)(adj < 0 ? -adj : adj));
        sb_puts(sb, e);
    }
    free(ds);
}
/* value rescaled to scale n, rounding HALF_UP (ties away from zero) */
static Clove *bd_round_half_up(Clove *v, int64_t n) {
    int64_t s = v->as.bigdec.s;
    if (n >= s) return mk_bigdec(bd_unscaled_at(v, n), n);
    Clove *d = pow10_big(s - n), *q, *r;
    big_divmod(v->as.bigdec.u, d, &q, &r);
    Clove *r2 = big_mul(big_abs(r), mk_int(2));
    if (big_cmp(r2, d) >= 0)
        q = big_addsub(q, mk_int(1), big_cmp(v->as.bigdec.u, mk_int(0)) < 0);
    return mk_bigdec(q, n);
}
/* plain notation, never E -- %f output and toPlainString agree on this */
static void bd_print_plain(SBuf *sb, Clove *v) {
    int64_t s = v->as.bigdec.s;
    if (s < 0) { v = mk_bigdec(bd_unscaled_at(v, 0), 0); s = 0; }
    char *ds = big_to_decimal(v->as.bigdec.u), *p = ds;
    if (*p == '-') { sb_putc(sb, '-'); p++; }
    int64_t nd = (int64_t)strlen(p);
    if (s == 0) sb_puts(sb, p);
    else if (nd > s) {
        for (int64_t i = 0; i < nd - s; i++) sb_putc(sb, p[i]);
        sb_putc(sb, '.'); sb_puts(sb, p + (nd - s));
    } else {
        sb_puts(sb, "0.");
        for (int64_t i = 0; i < s - nd; i++) sb_putc(sb, '0');
        sb_puts(sb, p);
    }
    free(ds);
}
/* correctly rounded: let strtod round the exact decimal text */
static double bd_to_double(Clove *v) {
    SBuf sb = {0}; bd_print(&sb, v);
    double d = strtod(sb.data, NULL);
    free(sb.data);
    return d;
}

/* (bigdec x) / (BigDecimal. x): strings parse exactly; a double goes through
 * its shortest repr, as BigDecimal.valueOf does, so (bigdec 0.1) is 0.1M */
static Clove *prim_to_bigdec(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; need_nargs(nargs, 1, "bigdec");
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_STRING) {
        Clove *d = bd_parse(v->as.str, strlen(v->as.str));
        if (!d) clove_error("NumberFormatException: invalid BigDecimal: \"%s\"", v->as.str);
        return d;
    }
    if (v != NIL && v->tag == CLOVE_DOUBLE) {
        if (!isfinite(v->as.d)) clove_error("NumberFormatException: infinite or NaN");
        SBuf sb = {0}; format_double(&sb, v->as.d);
        Clove *d = bd_parse(sb.data, sb.len);
        free(sb.data);
        return d;
    }
    if (v != NIL && (v->tag == CLOVE_INT || v->tag == CLOVE_BIGINT || v->tag == CLOVE_RATIO || v->tag == CLOVE_BIGDEC))
        return to_bigdec(v);
    clove_error("bigdec: expected a number or string, got %s", val_desc(v));
    return NIL;
}
static Clove *need_bigdec(Clove *v, const char *what) {
    if (v == NIL || v->tag != CLOVE_BIGDEC) clove_error("%s: expected a BigDecimal, got %s", what, val_desc(v));
    return v;
}
static Clove *prim_bd_unscaled(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs; return need_bigdec(argv[0], "unscaledValue")->as.bigdec.u;
}
static Clove *prim_bd_scale(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs; return mk_int(need_bigdec(argv[0], "scale")->as.bigdec.s);
}
static Clove *prim_mk_bigdec(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; need_nargs(nargs, 2, "clove/mk-bd");
    Clove *u = argv[0];
    if (u == NIL || (u->tag != CLOVE_INT && u->tag != CLOVE_BIGINT)) clove_error("clove/mk-bd: unscaled must be an integer");
    return mk_bigdec(u, as_int(argv[1], "clove/mk-bd"));
}
static Clove *prim_bd_to_ratio(CloveEnv *env, Clove **argv, int nargs) {   /* (rationalize 1.5M) */
    (void)env; (void)nargs;
    Clove *v = need_bigdec(argv[0], "rationalize");
    return make_ratio(rat_num(v), rat_den(v));
}

typedef enum { OP_ADD, OP_SUB, OP_MUL, OP_DIV } ArithOp;

static Clove *big_binop(ArithOp op, Clove *a, Clove *b) {
    switch (op) {
        case OP_ADD: return big_addsub(a, b, 0);
        case OP_SUB: return big_addsub(a, b, 1);
        case OP_MUL: return big_mul(a, b);
        default: return mk_int(0);  /* DIV handled separately */
    }
}

/* What an int64 overflow does:
 *   AR_CHECK   throw ArithmeticException "long overflow" -- Clojure's + - *
 *   AR_PROMOTE spill into a bigint                        -- +' -' *'
 *   AR_WRAP    two's-complement wraparound                -- unchecked-add etc.
 * A bigint operand always takes the exact path regardless of mode, and its
 * result stays a BigInt at any magnitude (Clojure's BigInt contagion). */
typedef enum { AR_WRAP, AR_CHECK, AR_PROMOTE } ArithMode;
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, cold))
#endif
static void long_overflow(void) { clove_error_cls("ArithmeticException", "long overflow"); }

/* a/b OP c/d OP ... over exact operands (nargs >= 2), as a reduced rational:
 * an integer when the denominator cancels, in compact (demoted) form. */
static Clove *ratio_fold(ArithOp op, Clove **argv, int nargs) {
    Clove *rn = rat_num(argv[0]), *rd = rat_den(argv[0]);
    for (int ai_ = 1; ai_ < nargs; ai_++) {
        Clove *n2 = rat_num(argv[ai_]), *d2 = rat_den(argv[ai_]);
        switch (op) {
            case OP_ADD: rn = big_addsub(big_mul(rn, d2), big_mul(n2, rd), 0); rd = big_mul(rd, d2); break;
            case OP_SUB: rn = big_addsub(big_mul(rn, d2), big_mul(n2, rd), 1); rd = big_mul(rd, d2); break;
            case OP_MUL: rn = big_mul(rn, n2); rd = big_mul(rd, d2); break;
            case OP_DIV: rn = big_mul(rn, d2); rd = big_mul(rd, n2); break;
        }
        Clove *g = big_gcd(rn, rd);    /* reduce each step to bound intermediates */
        if (!(g->tag == CLOVE_INT && g->as.i == 1)) { Clove *a, *b; big_divmod(rn, g, &a, NULL); big_divmod(rd, g, &b, NULL); rn = a; rd = b; }
    }
    return make_ratio(rn, rd);
}

static Clove *arith(ArithOp op, Clove **argv, int nargs, ArithMode mode) {
    size_t n = (size_t)nargs;
    bool is_float = false, is_big = false, is_ratio = false, is_dec = false;
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        Clove *v = argv[ai_];
        if (v->tag == CLOVE_DOUBLE) is_float = true;
        else if (v->tag == CLOVE_BIGINT) is_big = true;
        else if (v->tag == CLOVE_RATIO) is_ratio = true;
        else if (v->tag == CLOVE_BIGDEC) is_dec = true;
        else if (v->tag != CLOVE_INT)
            clove_error_cls(v == NIL ? "NullPointerException" : "ClassCastException",
                           "expected a number, got %s", val_desc(v));
    }
    if (n == 0) {
        if (op == OP_ADD) return mk_int(0);
        if (op == OP_MUL) return mk_int(1);
        clove_error("wrong number of args (0)");
    }
    /* Mixed kinds fold left, as Clojure's (+ a b c) is (+ (+ a b) c): the
     * long steps before a double still overflow, and ratios before a double
     * stay exact. Uniform argument lists take the fast paths below. */
    if (n > 2 && (is_float || is_big || is_ratio || is_dec)) {
        bool mixed = false;
        for (size_t i = 1; i < n && !mixed; i++) mixed = argv[i]->tag != argv[0]->tag;
        if (mixed) {
            Clove *pair[2] = { argv[0], NULL };
            for (size_t i = 1; i < n; i++) {
                pair[1] = argv[i];
                pair[0] = arith(op, pair, 2, mode);
            }
            return pair[0];
        }
    }
    if (is_float) goto float_path;
    /* a BigDecimal anywhere makes the result a BigDecimal (doubles aside) */
    if (is_dec) goto dec_path;
    /* division of exact integers yields an exact ratio (Clojure), so all
     * non-float division and anything touching a ratio takes the ratio path */
    if (op == OP_DIV || is_ratio) goto ratio_path;
    if (is_big) goto big_path;

    {
        int64_t acc = argv[0]->as.i;
        int ai_;
        if (n == 1) {
            if (op == OP_SUB) {  /* negate; INT64_MIN has no positive twin */
                if (acc == INT64_MIN && mode != AR_WRAP) {
                    if (mode == AR_PROMOTE) return big_addsub(mk_int(0), argv[0], 1);
                    long_overflow();
                }
                return mk_int((int64_t)(0u - (uint64_t)acc));  /* unsigned: no UB at MIN */
            }
            return mk_int(acc);   /* OP_DIV never gets here (ratio path) */
        }
        for (ai_ = 1; ai_ < nargs; ai_++) {
            int64_t x = argv[ai_]->as.i;
            if (mode != AR_WRAP) {    /* checked: throw, or spill into bigint */
                int64_t r; bool ovf;
                if (op == OP_ADD) ovf = __builtin_add_overflow(acc, x, &r);
                else if (op == OP_SUB) ovf = __builtin_sub_overflow(acc, x, &r);
                else ovf = __builtin_mul_overflow(acc, x, &r);
                if (ovf) {
                    if (mode == AR_CHECK) long_overflow();
                    Clove *b = mk_int(acc);
                    for (; ai_ < nargs; ai_++) b = big_binop(op, b, argv[ai_]);
                    return b;
                }
                acc = r;
            } else {   /* unchecked: wrap in unsigned to keep it well-defined (no UB) */
                uint64_t u = (uint64_t)acc, ux = (uint64_t)x;
                switch (op) {
                    case OP_ADD: u += ux; break;
                    case OP_SUB: u -= ux; break;
                    case OP_MUL: u *= ux; break;
                    default: break;
                }
                acc = (int64_t)u;
            }
        }
        return mk_int(acc);
    }

big_path: {
        Clove *acc = argv[0];
        if (n == 1) {
            if (op == OP_SUB) return to_bigint(big_addsub(mk_int(0), acc, 1));
            return to_bigint(acc);   /* OP_DIV never gets here (ratio path) */
        }
        for (int ai_ = 1; ai_ < nargs; ai_++)
            acc = big_binop(op, acc, argv[ai_]);
        return to_bigint(acc);
    }

ratio_path: {
        /* A whole result is a BigInt when a ratio or BigInt went in --
         * (+ 1/2 1/2) is 1N, (/ 4N 2) is 2N -- but Long division stays Long:
         * (/ 4 2) is 2. Clojure's RatioOps/BigIntOps versus LongOps. */
        Clove *r;
        if (n == 1) {
            Clove *rn = rat_num(argv[0]), *rd = rat_den(argv[0]);
            if (op == OP_DIV) r = make_ratio(rd, rn);                    /* reciprocal */
            else if (op == OP_SUB) r = make_ratio(big_addsub(mk_int(0), rn, 1), rd);
            else r = argv[0];
        } else r = ratio_fold(op, argv, nargs);
        if (r->tag == CLOVE_INT && (is_ratio || is_big)) r = to_bigint(r);
        return r;
    }

dec_path: {
        Clove *acc = to_bigdec(argv[0]);
        if (n == 1) {
            if (op == OP_SUB) return mk_bigdec(big_addsub(mk_int(0), acc->as.bigdec.u, 1), acc->as.bigdec.s);
            if (op == OP_DIV) return bd_div(mk_int(1), acc);
            return acc;
        }
        for (int ai_ = 1; ai_ < nargs; ai_++) {
            Clove *x = to_bigdec(argv[ai_]);
            int64_t sa = acc->as.bigdec.s, sb = x->as.bigdec.s, sm = sa > sb ? sa : sb;
            switch (op) {
                case OP_ADD: case OP_SUB:
                    acc = mk_bigdec(big_addsub(bd_unscaled_at(acc, sm), bd_unscaled_at(x, sm), op == OP_SUB), sm);
                    break;
                case OP_MUL: acc = mk_bigdec(big_mul(acc->as.bigdec.u, x->as.bigdec.u), sa + sb); break;
                case OP_DIV: acc = bd_div(acc, x); break;
            }
        }
        { int64_t p = bd_mc_precision(); if (p) acc = bd_round_sig(acc, p); }
        return acc;
    }

float_path:;
    double facc = as_num(argv[0]);
    int aj_;
    if (n == 1) {
        if (op == OP_SUB) return mk_double(-facc);
        if (op == OP_DIV) return mk_double(1.0 / facc);
        return mk_double(facc);
    }
    for (aj_ = 1; aj_ < nargs; aj_++) {
        double x = as_num(argv[aj_]);
        switch (op) {
            case OP_ADD: facc += x; break;
            case OP_SUB: facc -= x; break;
            case OP_MUL: facc *= x; break;
            case OP_DIV: facc /= x; break;  /* /0.0 → ±Infinity, like Clojure doubles */
        }
    }
    return mk_double(facc);
}

static Clove *prim_add(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_ADD, argv, nargs, AR_CHECK); }
static Clove *prim_sub(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_SUB, argv, nargs, AR_CHECK); }
static Clove *prim_mul(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_MUL, argv, nargs, AR_CHECK); }
static Clove *prim_div(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_DIV, argv, nargs, AR_CHECK); }
/* auto-promoting +' -' *' (Clojure): int64 overflow grows to bigint */
static Clove *prim_addq(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_ADD, argv, nargs, AR_PROMOTE); }
static Clove *prim_subq(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_SUB, argv, nargs, AR_PROMOTE); }
static Clove *prim_mulq(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_MUL, argv, nargs, AR_PROMOTE); }
/* unchecked-add/-subtract/-multiply (and unchecked-negate, the 1-arg -):
 * wrap like a JVM long. Hash mixers and LCGs depend on exactly this. */
static Clove *prim_unchecked_add(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_ADD, argv, nargs, AR_WRAP); }
static Clove *prim_unchecked_sub(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_SUB, argv, nargs, AR_WRAP); }
static Clove *prim_unchecked_mul(CloveEnv *env, Clove **argv, int nargs) { (void)env; return arith(OP_MUL, argv, nargs, AR_WRAP); }
static Clove *prim_numerator(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs; Clove *v = argv[0];
    if (v->tag == CLOVE_RATIO) return v->as.ratio.num;
    if (v->tag == CLOVE_INT || v->tag == CLOVE_BIGINT) return v;
    clove_error("numerator: not a rational");  return NIL;
}
static Clove *prim_denominator(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs; Clove *v = argv[0];
    if (v->tag == CLOVE_RATIO) return v->as.ratio.den;
    if (v->tag == CLOVE_INT || v->tag == CLOVE_BIGINT) return mk_int(1);
    clove_error("denominator: not a rational");  return NIL;
}

/* Sequential equality across lists, vectors and lazy seqs, Clojure-style:
 * (= [1 2 3] '(1 2 3)) is true. Seqs are forced one cell at a time, so a
 * finite side ends the walk: (= [0 1 2] (range)) is false, not a hang. */
static bool seq_eq(Clove *a, Clove *b) {
    clove_check_stack();   /* nested colls recurse: a coro has only 1 MiB */
    bool va = a->tag == CLOVE_VECTOR, vb = b->tag == CLOVE_VECTOR;
    Clove *la = va ? NULL : seq1(a), *lb = vb ? NULL : seq1(b);
    size_t ia = 0, ib = 0;
    for (;;) {
        bool done_a = va ? (ia >= vec_len(a)) : (la == NIL);
        bool done_b = vb ? (ib >= vec_len(b)) : (lb == NIL);
        if (done_a || done_b) return done_a && done_b;
        Clove *xa = va ? vec_nth(a, ia) : la->as.cons.head;
        Clove *xb = vb ? vec_nth(b, ib) : lb->as.cons.head;
        if (!clove_eq(xa, xb)) return false;
        if (va) ia++; else la = seq1(la->as.cons.tail);
        if (vb) ib++; else lb = seq1(lb->as.cons.tail);
    }
}

/* A sorted set/map is = to a hash set/map (or another sorted coll) with the same
 * contents — Clojure's = compares collections by category, not representation. */
static size_t collcount_(Clove *c) {
    return c->tag == CLOVE_SORTED ? sorted_count(c) : c->as.map.count;
}
static bool setlike_member_(Clove *s, Clove *x) {
    if (s->tag == CLOVE_SET) return set_contains(s, x, NULL);
    return sorted_contains(gc_root_envs[0], s, x);
}
static bool setlike_eq_(Clove *a, Clove *b) {
    if (collcount_(a) != collcount_(b)) return false;
    Clove *es = a->tag == CLOVE_SORTED ? sorted_entry_list(a) : set_element_list(a);
    for (Clove *e = es; e != NIL; e = e->as.cons.tail)
        if (!setlike_member_(b, e->as.cons.head)) return false;
    return true;
}
static bool maplike_eq_(Clove *a, Clove *b) {
    if (collcount_(a) != collcount_(b)) return false;
    Clove *es = a->tag == CLOVE_SORTED ? sorted_entry_list(a) : map_entry_list(a);
    for (Clove *e = es; e != NIL; e = e->as.cons.tail) {
        Clove *entry = e->as.cons.head, *k, *v, *bv;
        if (a->tag == CLOVE_SORTED) { k = vec_nth(entry, 0); v = vec_nth(entry, 1); }
        else { k = entry->as.cons.head; v = entry->as.cons.tail; }
        if (b->tag == CLOVE_MAP ? !map_find(b, k, &bv)
                               : !sorted_get(gc_root_envs[0], b, k, &bv)) return false;
        if (!clove_eq(v, bv)) return false;
    }
    return true;
}

static bool map_entry_in(Clove *k, Clove *v, void *b) {
    Clove *bv;
    return map_find(b, k, &bv) && clove_eq(v, bv);
}
static bool set_elem_in(Clove *k, Clove *v, void *b) {
    (void)v;
    return set_contains(b, k, NULL);
}

static bool is_jcoll(Clove *v);
static bool clove_eq(Clove *a, Clove *b) {
    if (a == b) return true;
    if (a == NULL || b == NULL) return false;
    if (a->tag == CLOVE_INT && b->tag == CLOVE_INT) return a->as.i == b->as.i;
    if (a->tag == CLOVE_ATOM && is_jcoll(a)) return clove_eq(a->as.atom.value, b);
    if (b->tag == CLOVE_ATOM && is_jcoll(b)) return clove_eq(a, b->as.atom.value);
    bool a_seq = a->tag == CLOVE_LIST || a->tag == CLOVE_VECTOR || a->tag == CLOVE_LAZY || a->tag == CLOVE_EMPTY;
    bool b_seq = b->tag == CLOVE_LIST || b->tag == CLOVE_VECTOR || b->tag == CLOVE_LAZY || b->tag == CLOVE_EMPTY;
    if (a_seq && b_seq)  /* to_seq also surfaces lazy tails hidden in lists */
        return seq_eq(a, b);
    /* sorted collections compare as their set/map category, across tags */
    if (a->tag == CLOVE_SORTED || b->tag == CLOVE_SORTED) {
        clove_check_stack();
        bool a_set = a->tag == CLOVE_SET || (a->tag == CLOVE_SORTED && !a->as.sorted.is_map);
        bool b_set = b->tag == CLOVE_SET || (b->tag == CLOVE_SORTED && !b->as.sorted.is_map);
        if (a_set && b_set) return setlike_eq_(a, b);
        bool a_map = a->tag == CLOVE_MAP || (a->tag == CLOVE_SORTED && a->as.sorted.is_map);
        bool b_map = b->tag == CLOVE_MAP || (b->tag == CLOVE_SORTED && b->as.sorted.is_map);
        if (a_map && b_map) return maplike_eq_(a, b);
        return false;
    }
    if (a->tag != b->tag) {
        /* Clojure's = is category-sensitive across the numeric tower: an exact
         * integer never equals a floating-point value (only == crosses that),
         * so (= -1 -1.0) is false. This matters for set/map literals like
         * #{-1 -1.0}, which are two distinct elements. Long and BigInt are
         * one category, though: (= 1 1N), and clove_hash agrees. */
        if ((a->tag == CLOVE_INT && b->tag == CLOVE_BIGINT) ||
            (a->tag == CLOVE_BIGINT && b->tag == CLOVE_INT))
            return big_cmp(a, b) == 0;
        return false;
    }
    switch (a->tag) {
        case CLOVE_NIL: return true;
        case CLOVE_BOOL: return a->as.b == b->as.b;
        case CLOVE_INT: return a->as.i == b->as.i;
        case CLOVE_BIGINT: return big_cmp(a, b) == 0;
        case CLOVE_RATIO: return big_cmp(a->as.ratio.num, b->as.ratio.num) == 0 &&
                                big_cmp(a->as.ratio.den, b->as.ratio.den) == 0;
        case CLOVE_DOUBLE: return a->as.d == b->as.d;
        case CLOVE_BIGDEC: return num_cmp(a, b) == 0;   /* (= 1.0M 1.00M), as Clojure */
        case CLOVE_SYMBOL: return a->as.sym == b->as.sym;
        case CLOVE_KEYWORD: return a->as.kw == b->as.kw;
        case CLOVE_STRING: return a->as.strx.nbytes == b->as.strx.nbytes &&
                                  memcmp(a->as.str, b->as.str, a->as.strx.nbytes) == 0;
        case CLOVE_CHAR: return a->as.chr == b->as.chr;
        case CLOVE_MAP: {
            /* a deftype with a custom equiv/equals (e.g. DataScript's Datom
             * compares only e/a/v/tx, ignoring its mutable hash/idx cache fields)
             * defines its own equality — Clojure's = dispatches to equiv, so
             * field-by-field map comparison is wrong for it. */
            { Clove *ty;
              static const char *KW_CT; if (!KW_CT) KW_CT = intern("clove/type", 10);
              if (map_find(a, mk_kw(KW_CT), &ty)) {
                  Clove *barg[1] = { b }, *out;
                  if (dispatch_deftype_method(gc_root_envs[0], a, "equiv", barg, 1, &out) ||
                      dispatch_deftype_method(gc_root_envs[0], a, "equals", barg, 1, &out))
                      return is_truthy(out);
              }
              if (map_find(b, mk_kw(KW_CT), &ty)) {   /* (= {:a 1} a-priority-map) */
                  Clove *aarg[1] = { a }, *out;
                  if (dispatch_deftype_method(gc_root_envs[0], b, "equiv", aarg, 1, &out))
                      return is_truthy(out);
              }
            }
            if (a->as.map.count != b->as.map.count) return false;
            clove_check_stack();
            return map_each(a, map_entry_in, b);
        }
        case CLOVE_SET:
            if (a->as.map.count != b->as.map.count) return false;
            clove_check_stack();
            return map_each(a, set_elem_in, b);
        default: return false;
    }
}

static Clove *prim_eq(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs == 0) return TRUE;
    Clove *first = argv[0];
    for (int i = 1; i < nargs; i++)
        if (!clove_eq(first, argv[i])) return FALSE;
    return TRUE;
}

static double as_num(Clove *v) {
    if (v->tag == CLOVE_INT) return (double)v->as.i;
    if (v->tag == CLOVE_DOUBLE) return v->as.d;
    if (v->tag == CLOVE_BIGINT) return big_to_double(v);
    if (v->tag == CLOVE_RATIO) return ratio_to_double(v);
    if (v->tag == CLOVE_BIGDEC) return bd_to_double(v);
    clove_error_cls(v == NIL ? "NullPointerException" : "ClassCastException",
                   "expected a number, got %s", val_desc(v));
    return 0;
}

/* Chained comparisons: (< 1 2 3) is true iff each adjacent pair satisfies OP. */
/* Numeric ordering across int/bigint/double; exact for bigints (a double
 * comparison would lose precision between adjacent large integers). */
static int num_cmp(Clove *a, Clove *b) {
    int ta = a->tag, tb = b->tag;
#define CLOVE_ISNUM(t) ((t) == CLOVE_INT || (t) == CLOVE_DOUBLE || (t) == CLOVE_BIGINT || (t) == CLOVE_RATIO || (t) == CLOVE_BIGDEC)
    if (!CLOVE_ISNUM(ta) || !CLOVE_ISNUM(tb))
        clove_error("can't compare numerically: got %s", val_desc(!CLOVE_ISNUM(ta) ? a : b));
    if (ta == CLOVE_DOUBLE || tb == CLOVE_DOUBLE) {
        double x = as_num(a), y = as_num(b); return x < y ? -1 : (x > y ? 1 : 0);
    }
    if (ta == CLOVE_RATIO || tb == CLOVE_RATIO || ta == CLOVE_BIGDEC || tb == CLOVE_BIGDEC)
        /* a/b ? c/d  <=>  a*d ? c*b (dens > 0); decimals read as fractions */
        return big_cmp(big_mul(rat_num(a), rat_den(b)), big_mul(rat_num(b), rat_den(a)));
    if (ta == CLOVE_BIGINT || tb == CLOVE_BIGINT) return big_cmp(a, b);
    int64_t x = a->as.i, y = b->as.i; return x < y ? -1 : (x > y ? 1 : 0);
}

#define COMPARISON(NAME, OP) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; \
        Clove *prev = NULL; \
        for (int ai_ = 0; ai_ < nargs; ai_++) { \
            Clove *v = argv[ai_]; \
            if (prev && !(num_cmp(prev, v) OP 0)) return FALSE; \
            prev = v; \
        } \
        return TRUE; \
    }

COMPARISON(lt, <)
COMPARISON(gt, >)
COMPARISON(le, <=)
COMPARISON(ge, >=)
COMPARISON(num_eq, ==)   /* == : numeric value-equality across the tower (1 == 1.0) */

/* Write `len` bytes to the current value of *out* (or *err* via binding): the
 * :clove/stdout / :clove/stderr sentinels go to the real streams (so nREPL capture
 * via clove_out still works); a StringWriter (a :StringBuilder) accumulates, which
 * is what binds with-out-str. The *out* binding pointer is cached — clove's
 * `binding` mutates the binding in place, so the cache stays correct. */
static Binding *g_out_binding;
static const char *g_kw_stderr;
static void emit_out(CloveEnv *env, const char *data, size_t len) {
    if (!g_out_binding) g_out_binding = root_find(env_root(env), intern("*out*", 5), NULL, false);
    Clove *w = g_out_binding ? g_out_binding->value : NIL;
    if (w == NIL) { fwrite(data, 1, len, COUT); return; }
    if (w->tag == CLOVE_KEYWORD) {
        if (!g_kw_stderr) g_kw_stderr = intern("clove/stderr", 12);
        fwrite(data, 1, len, w->as.kw == g_kw_stderr ? CERR : COUT);
        return;
    }
    if (w->tag == CLOVE_MAP) {            /* a StringWriter: append to its :v atom */
        Clove *vv;
        if (map_find(w, mk_kw(intern("v", 1)), &vv) && vv != NIL && vv->tag == CLOVE_ATOM) {
            Clove *old = vv->as.atom.value;
            const char *os = (old != NIL && old->tag == CLOVE_STRING) ? old->as.str : "";
            size_t ol = strlen(os);
            char *buf = xmalloc(ol + len + 1);
            memcpy(buf, os, ol); memcpy(buf + ol, data, len); buf[ol + len] = '\0';
            vv->as.atom.value = mk_str(buf, ol + len);
            free(buf);
            return;
        }
    }
    fwrite(data, 1, len, COUT);          /* unknown writer: fall back to stdout */
}

static Clove *prim_println(CloveEnv *env, Clove **argv, int nargs) {
    SBuf sb = {0};
    bool first = true;
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        if (!first) sb_putc(&sb, ' ');
        first = false;
        print_to(&sb, argv[ai_], false);
    }
    sb_putc(&sb, '\n');
    emit_out(env, sb.data ? sb.data : "", sb.len);
    free(sb.data);
    return NIL;
}

static Clove *prim_str(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs == 1 && argv[0] != NIL && argv[0]->tag == CLOVE_INT) {
        char buf[24];
        int n = snprintf(buf, sizeof buf, "%lld", (long long)argv[0]->as.i);
        return mk_str(buf, (size_t)n);
    }
    SBuf sb = {0};
    sb_grow(&sb, 1); sb.data[0] = '\0';
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        Clove *v = argv[ai_];
        if (v != NIL) str_to(&sb, v);  /* (str nil) => "" */
    }
    Clove *r = mk_str(sb.data, sb.len);
    free(sb.data);
    return r;
}

/* print-str / println-str: print semantics (raw strings, N/M suffixes),
 * NOT (str/join " " (map str xs)) -- str drops the suffix and quotes
 * strings nested in collections. */
static Clove *print_str_args(Clove **argv, int nargs, bool newline) {
    SBuf sb = {0};
    sb_grow(&sb, 1); sb.data[0] = '\0';
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        if (ai_) sb_putc(&sb, ' ');
        print_to(&sb, argv[ai_], false);
    }
    if (newline) sb_putc(&sb, '\n');
    Clove *r = mk_str(sb.data, sb.len);
    free(sb.data);
    return r;
}
static Clove *prim_print_str(CloveEnv *env, Clove **argv, int nargs) { (void)env; return print_str_args(argv, nargs, false); }
static Clove *prim_println_str(CloveEnv *env, Clove **argv, int nargs) { (void)env; return print_str_args(argv, nargs, true); }

static Clove *prim_pr_str(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    SBuf sb = {0};
    sb_grow(&sb, 1); sb.data[0] = '\0';
    bool first = true;
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        if (!first) sb_putc(&sb, ' ');
        first = false;
        print_to(&sb, argv[ai_], true);
    }
    Clove *r = mk_str(sb.data, sb.len);
    free(sb.data);
    return r;
}

static Clove *prim_not(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_bool(!is_truthy(argv[0]));
}

static Clove *prim_count(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    if (argv[0] == NIL || argv[0]->tag == CLOVE_EMPTY) return mk_int(0);
    if (argv[0]->tag == CLOVE_ATOM && is_jcoll(argv[0])) {
        Clove *inner[1] = { argv[0]->as.atom.value };
        return prim_count(env, inner, 1);
    }
    /* a deftype that implements Counted/count (e.g. a matrix) counts itself */
    { Clove *out; if (dispatch_deftype_method(env, argv[0], "count", NULL, 0, &out)) return out; }
    /* read the tag as an int — keeping no Clove* head copy. A live local holding
     * argv[0] would conservatively pin the whole realized chain through the walk
     * below (count O(n) live); the int dispatch leaves nothing for the scan. */
    int tag = argv[0]->tag;
    if (tag == CLOVE_LIST || tag == CLOVE_LAZY) {
        /* walk advancing the root — don't materialize the whole seq (to_seq
         * would also make count O(n) live). */
        int64_t n = 0;
        for (Clove *s = seq1_slot(&argv[0]); s != NIL; s = seq1_slot(&argv[0])) {
            n++;
            argv[0] = s->as.cons.tail;
        }
        return mk_int(n);
    }
    if (tag == CLOVE_VECTOR || tag == CLOVE_TVEC)
        return mk_int((int64_t)vec_len(argv[0]));
    if (tag == CLOVE_IARRAY)
        return mk_int((int64_t)argv[0]->as.iarr.n);
    if (tag == CLOVE_MAP || tag == CLOVE_SET || as_thash(argv[0], "count"))
        return mk_int((int64_t)argv[0]->as.map.count);
    if (tag == CLOVE_SORTED)
        return mk_int((int64_t)sorted_count(argv[0]));
    if (tag == CLOVE_STRING) return mk_int((int64_t)str_cp_count(argv[0]));
    clove_error("count: %s is not countable", val_desc(argv[0]));
    return NIL;
}

static Clove *prim_nth(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "nth");
    Clove *coll = argv[0];
    if (coll != NIL && coll->tag == CLOVE_ATOM && is_jcoll(coll)) coll = coll->as.atom.value;
    int64_t n = as_int(argv[1], "nth");
    int64_t orig_idx = n;            /* n is consumed by the seq loops below */
    Clove *not_found = nargs > 2
        ? argv[2] : NULL;
    if (coll == NIL) return not_found ? not_found : NIL;  /* (nth nil i) => nil */
    /* a deftype with Indexed/nth uses it; one that is only Sequential (a matrix
     * via its rows) falls back to seq-based nth, like Clojure. */
    if (coll && coll->tag == CLOVE_MAP) {
        Clove *out;
        if (dispatch_deftype_method(env, coll, "nth", argv + 1, nargs - 1, &out)) return out;
        if (dispatch_deftype_method(env, coll, "seq", NULL, 0, &out)) {
            for (Clove *l = to_seq(out); l != NIL; l = to_seq(l->as.cons.tail))
                if (n-- == 0) return l->as.cons.head;
            if (not_found) return not_found;
            clove_error_cls("IndexOutOfBoundsException", "nth: index %lld out of bounds", (long long)orig_idx);
        }
    }
    if (coll && coll->tag == CLOVE_IARRAY) {
        if (n >= 0 && n < (int64_t)coll->as.iarr.n) return iarr_get(coll, n);
        if (not_found) return not_found;
        clove_error_cls("IndexOutOfBoundsException", "nth: index %lld out of bounds for length %u", (long long)orig_idx, coll->as.iarr.n);
    }
    if (coll && (coll->tag == CLOVE_VECTOR || coll->tag == CLOVE_TVEC)) {
        if (n >= 0 && (size_t)n < vec_len(coll)) return vec_nth(coll, (size_t)n);
        if (not_found) return not_found;
        clove_error_cls("IndexOutOfBoundsException", "nth: index %lld out of bounds for length %zu", (long long)orig_idx, vec_len(coll));
    } else if (coll && coll->tag == CLOVE_STRING) {
        size_t ncp = str_cp_count(coll);
        if (n >= 0 && (size_t)n < ncp)
            return mk_char(str_cp_at(coll, (size_t)n));   /* (nth "abc" 1) => \b */
        if (not_found) return not_found;
        clove_error_cls("IndexOutOfBoundsException", "nth: index %lld out of bounds for length %zu", (long long)orig_idx, ncp);
    } else if (coll && (coll->tag == CLOVE_LIST || coll->tag == CLOVE_LAZY)) {
        /* advance argv[0] so a deep index into a lazy seq stays O(1) live */
        for (Clove *l = seq1_slot(&argv[0]); l && l->tag == CLOVE_LIST;
             argv[0] = l->as.cons.tail, l = seq1_slot(&argv[0]))
            if (n-- == 0) return l->as.cons.head;
    }
    if (not_found) return not_found;
    clove_error_cls("IndexOutOfBoundsException", "nth: index %lld out of bounds", (long long)orig_idx);
    return NIL;
}

/* conj onto a map goes through a deftype's own assoc, as APersistentMap.cons
 * does (clojure.data.priority-map keeps its indexes that way) */
static Clove *conj_assoc(CloveEnv *env, Clove *m, Clove *k, Clove *v) {
    Clove *out, *kv[2] = { k, v };
    if (dispatch_deftype_method(env, m, "assoc", kv, 2, &out)) return out;
    return map_assoc(m, k, v);
}
static Clove *prim_conj(CloveEnv *env, Clove **argv, int nargs) {
    if (nargs == 0) return mk_empty_vec();   /* (conj) => [] */
    Clove *r = argv[0];  /* nil works: conj onto nil yields a list */
    for (int i = 1; i < nargs; i++) {
        Clove *x = argv[i];
        if (r == NIL || r->tag == CLOVE_LIST || r->tag == CLOVE_LAZY ||
            r->tag == CLOVE_EMPTY) {
            Clove *prev = r;                         /* lazy: cons keeps it lazy */
            r = mk_cons(x, r->tag == CLOVE_EMPTY ? NIL : r);  /* () conjs to (x) */
            if (prev != NIL && prev->tag == CLOVE_LIST &&
                !is_arities_meta(prev->meta))   /* internal marker stays */
                r->meta = prev->meta;
        } else if (r->tag == CLOVE_VECTOR) {
            Clove *prev = r;
            r = vec_conj1(r, x);                    /* vectors grow at the back */
            if (prev->meta) r->meta = prev->meta;   /* queue tag etc. survive */
        } else if (r->tag == CLOVE_SET) {
            r = set_conj(r, x);
        } else if (r->tag == CLOVE_SORTED) {
            if (!r->as.sorted.is_map) r = sorted_put(env, r, x, x);
            else if (x == NIL) { /* no-op */ }
            else if (x->tag == CLOVE_VECTOR && vec_len(x) == 2)
                r = sorted_put(env, r, vec_nth(x, 0), vec_nth(x, 1));
            else if (x->tag == CLOVE_SORTED || x->tag == CLOVE_MAP) {
                for (Clove *e = to_seq(x); e != NIL; e = e->as.cons.tail) {
                    Clove *kv = e->as.cons.head;   /* [k v] (sorted) or (k . v) (map) */
                    Clove *k2 = kv->tag == CLOVE_VECTOR ? vec_nth(kv, 0) : kv->as.cons.head;
                    Clove *v2 = kv->tag == CLOVE_VECTOR ? vec_nth(kv, 1) : kv->as.cons.tail;
                    r = sorted_put(env, r, k2, v2);
                }
            } else clove_error("conj on sorted map: expected a [k v] entry or a map");
        } else if (r->tag == CLOVE_MAP) {
            /* (conj m [k v]) and (conj m {k v ...}) — Clojure semantics; nil is
             * a no-op, and a 2-element seq is accepted like a vector entry. */
            if (x == NIL) { /* no-op */ }
            else if (x->tag == CLOVE_VECTOR && vec_len(x) == 2) {
                r = conj_assoc(env, r, vec_nth(x, 0), vec_nth(x, 1));
            } else if (x->tag == CLOVE_MAP) {
                for (Clove *e = map_entry_list(x); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
                    r = conj_assoc(env, r, e->as.cons.head->as.cons.head,
                                  e->as.cons.head->as.cons.tail);
            } else if (x->tag == CLOVE_LIST || x->tag == CLOVE_LAZY) {
                Clove *s = to_seq(x);
                if (s != NIL && s->as.cons.tail != NIL)
                    r = conj_assoc(env, r, s->as.cons.head, s->as.cons.tail->as.cons.head);
                else clove_error("conj on map: expected a [k v] entry or a map");
            } else clove_error("conj on map: expected a [k v] entry or a map");
        } else clove_error("conj: can't add to %s", val_desc(r));
    }
    return r;
}

static Clove *prim_vector(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    size_t n = (size_t)nargs;
    Clove **items = xmalloc(sizeof(Clove *) * (n ? n : 1));
    size_t i = 0;
    for (int ai_ = 0; ai_ < nargs; ai_++)
        items[i++] = argv[ai_];
    Clove *v = mk_vector(items, n);
    free(items);
    return v;
}


static Clove *prim_apply(CloveEnv *env, Clove **argv, int nargs) {
    /* (apply f a b [c d]) => (f a b c d) — last arg is spliced. */
    Clove *fn = argv[0];
    size_t base = vsp;
    bool overflow = false;
    for (int i = 1; i < nargs - 1; i++) {
        if (vsp >= vstack_cap) { overflow = true; break; }
        vstack[vsp++] = argv[i];
    }
    /* Reserve headroom: seq1 below realizes the next lazy cell, whose thunk
     * needs operand space — if we fill the vstack to the brim, that realization
     * overflows. Bail to the heap path (which realizes from a clean vstack)
     * well before the cap. */
    size_t splice_lim = vstack_cap > 65536 ? vstack_cap - 65536 : vstack_cap;
    if (!overflow && nargs > 1)  /* splice the final collection — any seqable */
        for (Clove *s = seq1(argv[nargs - 1]); s != NIL; s = seq1(s->as.cons.tail)) {
            if (vsp >= splice_lim) { overflow = true; break; }
            vstack[vsp++] = s->as.cons.head;
        }
    if (!overflow) {
        Clove *r = apply(env, fn, &vstack[base], (int)(vsp - base));
        vsp = base;
        return r;
    }
    /* Huge apply ((apply str/concat/+ million-element-seq)): the args don't fit
     * on the value stack. Build argv on the heap instead. The spliced elements
     * stay GC-reachable through the seq, which is still on the vstack at
     * argv[nargs-1], so no extra rooting is needed. */
    vsp = base;
    size_t total = (nargs > 2 ? (size_t)(nargs - 2) : 0);
    for (Clove *s = seq1(argv[nargs - 1]); s != NIL; s = seq1(s->as.cons.tail)) total++;
    Clove **big = xmalloc(sizeof(Clove *) * (total ? total : 1));
    size_t k = 0;
    for (int i = 1; i < nargs - 1; i++) big[k++] = argv[i];
    for (Clove *s = seq1(argv[nargs - 1]); s != NIL; s = seq1(s->as.cons.tail))
        big[k++] = s->as.cons.head;
    Clove *r = apply(env, fn, big, (int)total);
    free(big);
    return r;
}

#define TYPE_PRED(NAME, EXPR) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; Clove *v = argv[0]; (void)v; \
        return mk_bool(EXPR); \
    }

TYPE_PRED(nil_p,     v == NIL)
TYPE_PRED(map_p,     v != NIL && (v->tag == CLOVE_MAP || (v->tag == CLOVE_SORTED && v->as.sorted.is_map)))
TYPE_PRED(set_p,     v != NIL && (v->tag == CLOVE_SET || (v->tag == CLOVE_SORTED && !v->as.sorted.is_map)))
TYPE_PRED(sorted_p,  v != NIL && v->tag == CLOVE_SORTED)
TYPE_PRED(list_p,    v != NIL && (v->tag == CLOVE_LIST || v->tag == CLOVE_EMPTY))
TYPE_PRED(vector_p,  v != NIL && v->tag == CLOVE_VECTOR)
TYPE_PRED(number_p,  v != NIL && (v->tag == CLOVE_INT || v->tag == CLOVE_DOUBLE || v->tag == CLOVE_BIGINT || v->tag == CLOVE_RATIO || v->tag == CLOVE_BIGDEC))
TYPE_PRED(decimal_p, v != NIL && v->tag == CLOVE_BIGDEC)
TYPE_PRED(int_p,     v != NIL && v->tag == CLOVE_INT)
TYPE_PRED(double_p,  v != NIL && v->tag == CLOVE_DOUBLE)
TYPE_PRED(string_p,  v != NIL && v->tag == CLOVE_STRING)
TYPE_PRED(char_p,    v != NIL && v->tag == CLOVE_CHAR)
TYPE_PRED(keyword_p, v != NIL && v->tag == CLOVE_KEYWORD)
TYPE_PRED(symbol_p,  v != NIL && v->tag == CLOVE_SYMBOL)
TYPE_PRED(fn_p,      v != NIL && (v->tag == CLOVE_FN || v->tag == CLOVE_NATIVE))
TYPE_PRED(zero_p,    as_num(v) == 0)
TYPE_PRED(pos_p,     as_num(v) > 0)
TYPE_PRED(neg_p,     as_num(v) < 0)

static Clove *prim_empty_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v == NIL || v->tag == CLOVE_EMPTY) return TRUE;
    if (v->tag == CLOVE_LIST) return FALSE;  /* a cons is never empty */
    if (v->tag == CLOVE_LAZY) return mk_bool(seq1(v) == NIL);
    if (v->tag == CLOVE_VECTOR) return mk_bool(vec_len(v) == 0);
    if (v->tag == CLOVE_MAP || v->tag == CLOVE_SET) {
        /* a deftype with its own count (e.g. PriorityMap) is empty by THAT
         * count, not by its field count (which is never zero) */
        Clove *out;
        if (v->tag == CLOVE_MAP &&
            dispatch_deftype_method(env, v, "count", NULL, 0, &out))
            return mk_bool(out != NIL && out->tag == CLOVE_INT && out->as.i == 0);
        return mk_bool(v->as.map.count == 0);
    }
    if (v->tag == CLOVE_STRING) return mk_bool(v->as.str[0] == '\0');
    if (v->tag == CLOVE_SORTED) return mk_bool(sorted_count(v) == 0);
    clove_error("empty?: %s is not a collection", val_desc(v));
    return NIL;
}

static Clove *prim_inc(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v->tag == CLOVE_DOUBLE) return mk_double(v->as.d + 1);
    /* bigints and ratios take the generic add: (inc 10000000000000000000N)
     * must not fail just because the value outgrew int64, and (inc 1/2) is
     * 3/2. Only the int64 fast path stays inline. */
    if (v->tag == CLOVE_BIGINT || v->tag == CLOVE_RATIO || v->tag == CLOVE_BIGDEC) {
        Clove *two[2] = { v, mk_int(1) };
        return arith(OP_ADD, two, 2, AR_CHECK);
    }
    int64_t r;
    if (__builtin_add_overflow(as_int(v, "inc"), (int64_t)1, &r)) long_overflow();
    return mk_int(r);
}

static Clove *prim_dec(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v->tag == CLOVE_DOUBLE) return mk_double(v->as.d - 1);
    if (v->tag == CLOVE_BIGINT || v->tag == CLOVE_RATIO || v->tag == CLOVE_BIGDEC) {
        Clove *two[2] = { v, mk_int(1) };
        return arith(OP_SUB, two, 2, AR_CHECK);
    }
    int64_t r;
    if (__builtin_sub_overflow(as_int(v, "dec"), (int64_t)1, &r)) long_overflow();
    return mk_int(r);
}

/* BigDecimal quot is Java's divideToIntegralValue: the truncated quotient at
 * the preferred scale (a.scale - b.scale), so (quot 7.5M 2) is 3.0M; rem is
 * a - quot*b. Both via the fraction view of each operand. */
static Clove *bd_quot(Clove *a, Clove *b) {
    Clove *A = to_bigdec(a), *B = to_bigdec(b), *q;
    big_divmod(big_mul(rat_num(A), rat_den(B)), big_mul(rat_den(A), rat_num(B)), &q, NULL);
    int64_t pref = A->as.bigdec.s - B->as.bigdec.s;
    if (pref >= 0) return mk_bigdec(big_mul(q, pow10_big(pref)), pref);
    if (big_is_zero(q)) return mk_bigdec(q, pref);      /* Java: 0E+3, not 0 */
    int64_t sc = 0; Clove *qq, *r;
    while (sc > pref && !big_is_zero(q)) {
        big_divmod(q, mk_int(10), &qq, &r); if (!big_is_zero(r)) break; q = qq; sc--;
    }
    return mk_bigdec(q, sc);
}
static Clove *bd_rem(Clove *a, Clove *b) {
    Clove *m[2] = { bd_quot(a, b), b };
    Clove *s[2] = { a, arith(OP_MUL, m, 2, AR_CHECK) };
    return arith(OP_SUB, s, 2, AR_CHECK);
}

/* quot, rem and mod ('q', 'r', 'm') over Clojure's operand categories: any
 * double makes the op double, else any BigDecimal, else exact (ratios give a
 * BigInt quotient, like Numbers.quotient). mod is rem shifted to the
 * divisor's sign. */
static Clove *num_qrm(Clove *x, Clove *y, char op, const char *what) {
    if (x->tag == CLOVE_INT && y->tag == CLOVE_INT) {
        int64_t a = x->as.i, b = y->as.i;
        if (b == 0) clove_error_cls("ArithmeticException", "Divide by zero");
        if (b == -1) return mk_int(op == 'q' ? (int64_t)(0 - (uint64_t)a) : 0);   /* MIN/-1 wraps, as on the JVM */
        if (op == 'q') return mk_int(a / b);
        int64_t m = a % b;
        if (op == 'm' && m != 0 && ((m < 0) != (b < 0))) m += b;
        return mk_int(m);
    }
    if (!CLOVE_ISNUM(x->tag)) as_int(x, what);   /* the type error */
    if (!CLOVE_ISNUM(y->tag)) as_int(y, what);
    if (x->tag == CLOVE_DOUBLE || y->tag == CLOVE_DOUBLE) {
        double n = as_num(x), d = as_num(y), t;
        if (d == 0) clove_error_cls("ArithmeticException", "Divide by zero");
        double q = n / d;
        if (q > -9.2233720368547758e18 && q < 9.2233720368547758e18) t = (double)(int64_t)q;
        else if (isfinite(q)) t = trunc(q);
        else { clove_error_cls("NumberFormatException", "Infinite or NaN"); t = 0; }
        if (op == 'q') return mk_double(t);
        /* two roundings, as in Java: a compiler that fuses this into an fma
         * (-mfma, arm64) keeps a residue that mod turns into a whole divisor */
        volatile double prod = t * d;
        double m = n - prod;
        if (op == 'm' && m != 0 && (n > 0) != (d > 0)) m += d;   /* NaN stays NaN */
        return mk_double(m);
    }
    Clove *r;
    if (x->tag == CLOVE_BIGDEC || y->tag == CLOVE_BIGDEC) {
        if (op == 'q') return bd_quot(x, y);
        r = bd_rem(x, y);
    } else if (x->tag == CLOVE_RATIO || y->tag == CLOVE_RATIO) {
        Clove *q, *den = big_mul(rat_den(x), rat_num(y));
        big_divmod(big_mul(rat_num(x), rat_den(y)), den, &q, NULL);
        q = to_bigint(q);
        if (op == 'q') return q;
        Clove *m[2] = { q, y };
        Clove *s[2] = { x, arith(OP_MUL, m, 2, AR_CHECK) };
        r = arith(OP_SUB, s, 2, AR_CHECK);
    } else {
        Clove *q; big_divmod(x, y, &q, &r);
        if (op == 'q') return to_bigint(q);
        r = to_bigint(r);
    }
    if (op == 'm' && num_cmp(r, mk_int(0)) != 0 &&
        (num_cmp(x, mk_int(0)) > 0) != (num_cmp(y, mk_int(0)) > 0)) {
        Clove *two[2] = { r, y };
        r = arith(OP_ADD, two, 2, AR_CHECK);
    }
    return r;
}

static Clove *prim_mod(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 2, "mod");
    return num_qrm(argv[0], argv[1], 'm', "mod");
}

/* ── Map primitives (HAMT engine — see the HAMT section above) ── */

static Clove *prim_hash_map(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs % 2 != 0) clove_error("hash-map needs an even number of arguments");
    Clove *m = mk_map();
    for (int i = 0; i < nargs; i += 2)
        m = map_assoc(m, argv[i], argv[i + 1]);
    return m;
}

/* ── primitive int64 arrays ──
 * Flat cell-owned buffer: 8 bytes/element vs ~160 for the old transient-vector
 * shim; aget/aset are O(1) loads/stores with no allocation (beyond the
 * smallint cache covering most aget results). */
static Clove *mk_iarray_of(uint32_t n, bool dbl) {
    Clove *a = alloc(CLOVE_IARRAY);
    a->as.iarr.n = n;
    a->as.iarr.dbl = dbl;
    a->as.iarr.data = xmalloc(sizeof(int64_t) * (n ? n : 1));
    memset(a->as.iarr.data, 0, sizeof(int64_t) * (n ? n : 1));   /* 0 and 0.0 are both all-zero bits */
    gc_extra_bytes += sizeof(int64_t) * (n ? n : 1);
    return a;
}

/* Element access. memcpy rather than a cast through int64_t*: type-punning a
 * double through an integer pointer is undefined, and every compiler folds
 * these into a single load/store anyway. */
static Clove *iarr_get(Clove *a, int64_t i) {
    if (!a->as.iarr.dbl) return mk_int(a->as.iarr.data[i]);
    double d; memcpy(&d, &a->as.iarr.data[i], sizeof d);
    return mk_double(d);
}
static void iarr_set(Clove *a, int64_t i, Clove *v, const char *what) {
    if (a->as.iarr.bytes) { a->as.iarr.data[i] = (int8_t)(uint8_t)as_int(v, what); return; }  /* Number.byteValue */
    if (!a->as.iarr.dbl) { a->as.iarr.data[i] = as_int(v, what); return; }
    double d = as_num(v);   /* any number widens in, as Clojure's aset-double does --
                             * deliberately looser than the JVM's reflective aset,
                             * which rejects (aset doubles i 7) for a long 7 */
    memcpy(&a->as.iarr.data[i], &d, sizeof d);
}

/* (T-array n) / (T-array n init) / (T-array coll), shared by both element
 * types -- they differ only in what a slot holds. */
static Clove *array_ctor(Clove **argv, int nargs, bool dbl, const char *name) {
    Clove *a0 = argv[0];
    bool bytes = !strcmp(name, "byte-array");
    int64_t size;
    if (int_value(a0, &size)) {
        if (size < 0 || size > (int64_t)UINT32_MAX)
            clove_error("%s: bad size %lld", name, (long long)size);
        Clove *arr = mk_iarray_of((uint32_t)size, dbl);
        arr->as.iarr.bytes = bytes;
        if (nargs > 1)
            for (uint32_t i = 0; i < arr->as.iarr.n; i++) iarr_set(arr, i, argv[1], name);
        return arr;
    }
    Clove *s = to_seq(a0);
    size_t n = list_len(s);
    Clove *arr = mk_iarray_of((uint32_t)n, dbl);
    arr->as.iarr.bytes = bytes;
    size_t i = 0;
    for (Clove *l = s; l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
        iarr_set(arr, i++, l->as.cons.head, name);
    return arr;
}

static Clove *prim_int_array(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; return array_ctor(argv, nargs, false, "int-array");
}

static Clove *prim_byte_array(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; return array_ctor(argv, nargs, false, "byte-array");
}
/* (bytes? x): a byte-array, as made by byte-array */
static Clove *prim_bytes_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    return mk_bool(argv[0] != NIL && argv[0]->tag == CLOVE_IARRAY && argv[0]->as.iarr.bytes);
}

static Clove *prim_double_array(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; return array_ctor(argv, nargs, true, "double-array");
}

static Clove *prim_aget(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "aget");
    Clove *a = argv[0];
    for (; nargs > 2; nargs--, argv++) {   /* (aget a i j ..): walk in */
        Clove *step[2] = {a, argv[1]};
        a = prim_aget(env, step, 2);
    }
    if (a != NIL && a->tag == CLOVE_IARRAY) {
        int64_t i = as_int(argv[1], "aget");
        if (i < 0 || i >= (int64_t)a->as.iarr.n)
            clove_error_cls("IndexOutOfBoundsException", "aget: index %lld out of bounds for length %u", (long long)i, a->as.iarr.n);
        return iarr_get(a, i);
    }
    /* legacy path: transient vectors / vectors behave as arrays */
    Clove *two[2] = {a, argv[1]};
    return prim_nth(env, two, 2);
}

static Clove *prim_aset(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 3, "aset");
    if (nargs > 3) {                       /* (aset a i j .. v): walk in */
        Clove *a = argv[0];
        for (; nargs > 3; nargs--, argv++) {
            Clove *step[2] = {a, argv[1]};
            a = prim_aget(env, step, 2);
        }
        Clove *last[3] = {a, argv[1], argv[2]};
        return prim_aset(env, last, 3);
    }
    Clove *a = argv[0];
    if (a != NIL && a->tag == CLOVE_IARRAY) {
        int64_t i = as_int(argv[1], "aset");
        if (i < 0 || i >= (int64_t)a->as.iarr.n)
            clove_error_cls("IndexOutOfBoundsException", "aset: index %lld out of bounds for length %u", (long long)i, a->as.iarr.n);
        /* an int array stores what it is handed or refuses, like the JVM's
         * aset: (aset ints 0 2.5) must not quietly keep 2. The constructors
         * still coerce -- (int-array [1.5]) truncates, as Clojure's does. */
        if (!a->as.iarr.dbl && (argv[2] == NIL || argv[2]->tag != CLOVE_INT))
            clove_error("aset: argument type mismatch: an int array can't hold %s", val_desc(argv[2]));
        iarr_set(a, i, argv[2], "aset");
        return argv[2];
    }
    Clove *r = prim_assoc_bang(env, argv, 3);          /* legacy transient path */
    (void)r;
    return argv[2];
}

static Clove *prim_alength(CloveEnv *env, Clove **argv, int nargs) {
    Clove *a = argv[0];
    if (a != NIL && a->tag == CLOVE_IARRAY) return mk_int((int64_t)a->as.iarr.n);
    return prim_count(env, argv, nargs);
}

static Clove *prim_get(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "get");
    Clove *coll = argv[0];
    if (coll != NIL && coll->tag == CLOVE_ATOM && is_jcoll(coll)) coll = coll->as.atom.value;
    Clove *k = argv[1];
    Clove *dflt = nargs > 2
        ? argv[2] : NIL;
    if (coll != NIL && coll->tag == CLOVE_MAP) {
        Clove *out;
        if (map_find(coll, k, &out)) return out;
        /* not a field key — a deftype implementing ILookup/valAt (e.g. a matrix
         * indexed by row) gets the lookup; plain maps/records just fall through. */
        if (dispatch_deftype_method(env, coll, "valAt", argv + 1, nargs - 1, &out)) return out;
    } else if (coll != NIL && coll->tag == CLOVE_SET) {
        Clove *out;
        if (set_contains(coll, k, &out)) return out;
    } else if (as_thash(coll, "get")) {
        Clove *out;
        if (coll->as.map.is_set ? set_contains(coll, k, &out) : map_find(coll, k, &out)) return out;
    } else if (coll != NIL && coll->tag == CLOVE_SORTED) {
        Clove *out;
        if (sorted_get(env, coll, k, &out)) return out;
    } else if (coll != NIL) {
        int64_t i;   /* integer keys of indexed colls: a Long or a small BigInt */
        if (!int_value(k, &i) || i < 0) return dflt;
        if (coll->tag == CLOVE_IARRAY) {
            if (i < (int64_t)coll->as.iarr.n) return iarr_get(coll, i);
        } else if (coll->tag == CLOVE_VECTOR || coll->tag == CLOVE_TVEC) {
            if ((size_t)i < vec_len(coll)) return vec_nth(coll, (size_t)i);
        } else if (coll->tag == CLOVE_STRING) {
            if ((size_t)i < str_cp_count(coll))   /* (get s i) => char */
                return mk_char(str_cp_at(coll, (size_t)i));
        }
    }
    return dflt;
}

static Clove *prim_get_in(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "get-in");
    Clove *m = argv[0], *ks = argv[1];
    Clove *missing = nargs > 2 ? alloc(CLOVE_EMPTY) : NIL;   /* a fresh cell: no value is it */
    if (ks != NIL && ks->tag == CLOVE_VECTOR) {
        for (size_t i = 0; i < vec_len(ks); i++) {
            Clove *a[3] = {m, vec_nth(ks, i), missing};
            m = prim_get(env, a, 3);
            if (m == missing && nargs > 2) return argv[2];
        }
        return m;
    }
    for (Clove *l = to_seq(ks); l != NIL && l->tag == CLOVE_LIST; l = to_seq(l->as.cons.tail)) {
        Clove *a[3] = {m, l->as.cons.head, missing};
        m = prim_get(env, a, 3);
        if (m == missing && nargs > 2) return argv[2];
    }
    return m;
}

static Clove *prim_assoc(CloveEnv *env, Clove **argv, int nargs) {
    Clove *coll = argv[0];
    if (coll == NIL) coll = mk_map();
    Clove *r = coll;
    if ((nargs - 1) % 2 != 0) clove_error("assoc needs key-value pairs");
    for (int i = 1; i < nargs; i += 2) {
        Clove *k = argv[i], *v = argv[i + 1];
        if (r->tag == CLOVE_MAP) {
            /* a deftype implementing Associative/assoc (a structure/matrix indexed
             * by position) updates through its own assoc, not the field map. This
             * is what lets reverse-mode AD's (assoc-in x [i] perturbation) work. */
            Clove *out, *kv[2] = { k, v };
            if (dispatch_deftype_method(env, r, "assoc", kv, 2, &out)) { r = out; continue; }
            r = map_assoc(r, k, v);
        }
        else if (r->tag == CLOVE_SORTED && r->as.sorted.is_map) {
            r = sorted_put(env, r, k, v);
        }
        else if (r->tag == CLOVE_VECTOR) {
            int64_t idx;
            if (!int_value(k, &idx))
                clove_error("assoc: vector index must be an integer, got %s", val_desc(k));
            if (idx < 0)
                clove_error_cls("IndexOutOfBoundsException", "assoc: index %lld out of bounds for length %zu", (long long)idx, vec_len(r));
            r = vec_assoc_idx(r, (size_t)idx, v);  /* assoc at len appends */
        } else clove_error("assoc: %s is not associative", val_desc(r));
    }
    return r;
}

static Clove *prim_dissoc(CloveEnv *env, Clove **argv, int nargs) {
    Clove *m = argv[0];
    if (m == NIL) return NIL;
    if (m->tag == CLOVE_SORTED && m->as.sorted.is_map) {
        for (int i = 1; i < nargs; i++) m = sorted_remove(env, m, argv[i]);
        return m;
    }
    if (m->tag != CLOVE_MAP) clove_error("dissoc: expected a map, got %s", val_desc(m));
    for (int i = 1; i < nargs; i++) {
        Clove *out;   /* a deftype's own dissoc: IPersistentMap.without */
        m = dispatch_deftype_method(env, m, "without", &argv[i], 1, &out) ? out : map_dissoc_one(m, argv[i]);
    }
    return m;
}

/* keys (kv=0) / vals (kv=1) for a hash or sorted map. */
static Clove *map_kv_list(Clove *m, int kv) {
    Clove *out = NIL, **t = &out;
    if (m->tag == CLOVE_SORTED) {
        for (Clove *e = sorted_entry_list(m); e != NIL; e = e->as.cons.tail) {
            *t = mk_cons(vec_nth(e->as.cons.head, kv), NIL);
            t = &(*t)->as.cons.tail;
        }
    } else {
        for (Clove *e = map_entry_list(m); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            *t = mk_cons(kv ? e->as.cons.head->as.cons.tail : e->as.cons.head->as.cons.head, NIL);
            t = &(*t)->as.cons.tail;
        }
    }
    return out;
}

/* Like Clojure, keys/vals also accept a SEQUENCE of map entries —
 * (vals (sort-by f a-map)) is the canonical producer (meander does this). */
static Clove *entry_side_list(Clove *m, int side, const char *what) {
    Clove *out = NIL, **t = &out;
    for (Clove *l = to_seq(m); l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
        Clove *e = l->as.cons.head;
        Clove *v;
        if (e != NIL && e->tag == CLOVE_VECTOR && vec_len(e) == 2)
            v = vec_nth(e, (size_t)side);
        else if (e != NIL && e->tag == CLOVE_LIST && e->as.cons.tail != NIL)
            v = side == 0 ? e->as.cons.head : e->as.cons.tail->as.cons.head;
        else {
            clove_error("%s: expected map entries, got %s", what, val_desc(e));
            return NIL;
        }
        *t = mk_cons(v, NIL);
        t = &(*t)->as.cons.tail;
    }
    return out;
}

static Clove *prim_keys(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *m = argv[0];
    if (m == NIL) return NIL;
    if (m->tag == CLOVE_LIST || m->tag == CLOVE_LAZY || m->tag == CLOVE_EMPTY || m->tag == CLOVE_VECTOR)
        return entry_side_list(m, 0, "keys");
    if (m->tag != CLOVE_MAP && m->tag != CLOVE_SORTED) clove_error("keys: expected a map, got %s", val_desc(m));
    { Clove *sq; if (dispatch_deftype_method(env, m, "seq", NULL, 0, &sq)) return entry_side_list(sq, 0, "keys"); }
    return map_kv_list(m, 0);
}

static Clove *prim_vals(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *m = argv[0];
    if (m == NIL) return NIL;
    if (m->tag == CLOVE_LIST || m->tag == CLOVE_LAZY || m->tag == CLOVE_EMPTY || m->tag == CLOVE_VECTOR)
        return entry_side_list(m, 1, "vals");
    if (m->tag != CLOVE_MAP && m->tag != CLOVE_SORTED) clove_error("vals: expected a map, got %s", val_desc(m));
    { Clove *sq; if (dispatch_deftype_method(env, m, "seq", NULL, 0, &sq)) return entry_side_list(sq, 1, "vals"); }
    return map_kv_list(m, 1);
}

static Clove *prim_contains_p(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "contains?");
    Clove *coll = argv[0];
    if (coll != NIL && coll->tag == CLOVE_ATOM && is_jcoll(coll)) coll = coll->as.atom.value;
    Clove *k = argv[1];
    if (coll == NIL) return FALSE;
    if (coll->tag == CLOVE_MAP) {
        Clove *out;
        if (dispatch_deftype_method(env, coll, "containsKey", &argv[1], 1, &out)) return mk_bool(is_truthy(out));
        return mk_bool(map_find(coll, k, NULL));
    }
    if (coll->tag == CLOVE_SET) return mk_bool(set_contains(coll, k, NULL));
    if (as_thash(coll, "contains?"))
        return mk_bool(coll->as.map.is_set ? set_contains(coll, k, NULL) : map_find(coll, k, NULL));
    if (coll->tag == CLOVE_SORTED) return mk_bool(sorted_contains(env, coll, k));
    if (coll->tag == CLOVE_VECTOR)  /* contains? checks INDEX presence on vectors */
    {   int64_t i;
        return mk_bool(int_value(k, &i) && i >= 0 && (size_t)i < vec_len(coll)); }
    clove_error("contains?: %s is not associative", val_desc(coll));
    return NIL;
}

static Clove *prim_merge(CloveEnv *env, Clove **argv, int nargs) {
    Clove *r = NIL;
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        Clove *m = argv[ai_];
        if (m == NIL) continue;
        bool mapish = m->tag == CLOVE_MAP || m->tag == CLOVE_SORTED;
        if (r == NIL) {
            if (mapish) { r = m; continue; }
            r = mk_map();
        }
        if (!mapish || (r->tag != CLOVE_MAP && r->tag != CLOVE_SORTED)) {
            Clove *ca[2] = { r, m };
            r = prim_conj(env, ca, 2);
            continue;
        }
        /* preserve the first map's type (a sorted map merges into a sorted map) */
        if (m->tag == CLOVE_SORTED) {
            for (Clove *e = sorted_entry_list(m); e != NIL; e = e->as.cons.tail) {
                Clove *ca[2] = { r, e->as.cons.head };   /* head is a [k v] entry */
                r = prim_conj(env, ca, 2);
            }
        } else {
            for (Clove *e = map_entry_list(m); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
                Clove *pair[2] = { e->as.cons.head->as.cons.head, e->as.cons.head->as.cons.tail };
                Clove *ca[2] = { r, mk_vector(pair, 2) };
                r = prim_conj(env, ca, 2);
            }
        }
    }
    return r;
}

static Clove *prim_rem(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 2, "rem");
    return num_qrm(argv[0], argv[1], 'r', "rem");
}

static Clove *prim_list(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs == 0) return EMPTY;   /* (list) => () */
    Clove *out = NIL;
    for (int i = nargs - 1; i >= 0; i--) out = mk_cons(argv[i], out);
    return out;
}

static Clove *prim_first(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    /* sorted colls: O(log n) leftmost walk — (first sorted-map) previously
     * materialized the WHOLE entry list, making priority-queue peek O(n). */
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_SORTED) {
        Clove *node = v->as.sorted.root;
        if (node == NIL) return NIL;
        while (node->as.tnode.left != NIL) node = node->as.tnode.left;
        if (v->as.sorted.is_map) {
            Clove *kv[2] = { node->as.tnode.key, node->as.tnode.val };
            return mk_vector(kv, 2);
        }
        return node->as.tnode.key;
    }
    if (v != NIL && v->tag == CLOVE_VECTOR) return vec_len(v) ? vec_nth(v, 0) : NIL;
    Clove *s = seq1_slot(&argv[0]);  /* advances the root: skipping into a long
                                       lazy chain (e.g. filter) stays O(1) live */
    return s == NIL ? NIL : s->as.cons.head;
}

static Clove *prim_rest(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *s = seq1(argv[0]);
    if (s == NIL) return EMPTY;                 /* (rest ()) / (rest nil) => () */
    Clove *t = s->as.cons.tail;                  /* tail may be lazy */
    return (t == NIL) ? EMPTY : t;              /* a finished list rests to () */
}

static Clove *vec_seq_from(Clove *v, size_t start);
/* (next coll) is (seq (rest coll)); a vector starts its seq at index 1
 * instead of building one from 0 and dropping the head */
static Clove *prim_next(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 1, "next");
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_VECTOR) return vec_seq_from(v, 1);
    return seq1(prim_rest(env, argv, 1));
}

/* update, update-in and assoc-in compose get, f and assoc exactly as the
 * Clojure definitions do, but walk the key path in C: no interpreted call
 * (and call frame) per level. */
static Clove *prim_update(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 3, "update");
    size_t base = vsp;
    vpush(prim_get(env, argv, 2));
    for (int i = 3; i < nargs; i++) vpush(argv[i]);
    Clove *nv = apply(env, argv[2], &vstack[base], nargs - 2);
    vsp = base;
    Clove *a[3] = { argv[0], argv[1], nv };
    return prim_assoc(env, a, 3);
}

/* Along the path ks: f NULL puts v (assoc-in), else applies f to the old
 * value and args (update-in). An empty path is the single key nil, as
 * Clojure's [k & ks] destructuring makes it. */
static Clove *path_update(CloveEnv *env, Clove *m, Clove *ks, Clove *f, Clove *v,
                          Clove **args, int nargs) {
    size_t base = vsp;
    bool isvec = ks != NIL && ks->tag == CLOVE_VECTOR;
    size_t n = isvec ? vec_len(ks) : 0, i = 0;
    Clove *s = isvec ? NIL : seq1(ks);
    for (;;) {       /* push each level's map and key; rooted on the vstack */
        Clove *k;
        bool last;
        if (isvec) {
            k = i < n ? vec_nth(ks, i) : NIL;
            last = ++i >= n;
        } else {
            k = s == NIL ? NIL : s->as.cons.head;
            s = s == NIL ? NIL : seq1(s->as.cons.tail);
            last = s == NIL;
        }
        vpush(m);
        vpush(k);
        if (last) break;
        Clove *g[2] = { m, k };
        m = prim_get(env, g, 2);
    }
    Clove *val = v;
    if (f) {
        Clove *g[2] = { vstack[vsp - 2], vstack[vsp - 1] };
        size_t ab = vsp;
        vpush(prim_get(env, g, 2));
        for (int j = 0; j < nargs; j++) vpush(args[j]);
        val = apply(env, f, &vstack[ab], nargs + 1);
        vsp = ab;
    }
    while (vsp > base) {
        Clove *a[3] = { vstack[vsp - 2], vstack[vsp - 1], val };
        val = prim_assoc(env, a, 3);
        vsp -= 2;
    }
    return val;
}

static Clove *prim_update_in(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 3, "update-in");
    return path_update(env, argv[0], argv[1], argv[2], NULL, argv + 3, nargs - 3);
}

static Clove *prim_assoc_in(CloveEnv *env, Clove **argv, int nargs) {
    if (nargs != 3) clove_error("wrong number of args (%d) passed to assoc-in", nargs);
    return path_update(env, argv[0], argv[1], NULL, argv[2], NULL, 0);
}

static Clove *prim_second(CloveEnv *env, Clove **argv, int nargs) {
    /* (first (rest x)) — go through first so a LAZY rest (e.g. a partition
     * group) is realized rather than reading an unforced cons head. */
    Clove *r = prim_rest(env, argv, nargs);
    Clove *fargv[1] = { r };
    return prim_first(env, fargv, 1);
}

static Clove *prim_cons(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *h = argv[0];
    Clove *t = argv[1];
    /* Lazy tails stay lazy — the backbone of lazy-seq pipelines. */
    if (!(t != NIL && (t->tag == CLOVE_LAZY || t->tag == CLOVE_LIST)))
        t = to_seq(t);  /* (cons 1 [2 3]) => (1 2 3); (cons 1 2) errors */
    return mk_cons(h, t);
}

/* ── Seq library ── */

/* The seq of a vector from index start: up to 32 conses, then a lazy cell
 * that yields the next 32 when forced (see lazy_force). (seq v), first and
 * rest on a big vector stay O(1) instead of copying it into a list. */
static Clove *vec_seq_from(Clove *v, size_t start) {
    size_t n = vec_len(v);
    if (start >= n) return NIL;
    size_t end = start + 32 < n ? start + 32 : n;
    Clove *out = NIL;
    if (end < n) {
        out = alloc(CLOVE_LAZY);
        out->as.lazy.thunk = v;
        out->as.lazy.vidx = (uint32_t)end;
    }
    for (size_t i = end; i > start; i--) out = mk_cons(vec_nth(v, i - 1), out);
    return out;
}

/* Force a lazy cell once; thunk dropped after so its closure can be GC'd.
 * The thunk often returns ANOTHER lazy seq (e.g. (lazy-seq (map f xs)) yields
 * the map's own lazy); force through that chain to a realized cons/NIL before
 * caching, the way Clojure's LazySeq.seq() flattens nested LazySeqs. Crucially
 * `done` stays false during this, so a self-referential seq that re-enters its
 * own force (chunk-map* walking the tail) still sees this cell as unrealized
 * and stops there instead of looping forever. */
static Clove *lazy_force(Clove *l);

/* A forced cell whose thunk returned another lazy cell is "forwarded": done,
 * with that cell in `cached`. Follow the chain to its realized value and
 * point every cell on it straight there. */
static Clove *lazy_resolve(Clove *l) {
    Clove *x = l;
    while (x != NULL && x != NIL && x->tag == CLOVE_LAZY && x->as.lazy.done)
        x = x->as.lazy.cached;
    Clove *r = (x != NULL && x != NIL && x->tag == CLOVE_LAZY) ? lazy_force(x) : x;
    for (Clove *p = l; p != x; ) {
        Clove *next = p->as.lazy.cached;
        p->as.lazy.cached = r;
        p = next;
    }
    return r;
}

/* Is l (after any forwarding) a lazy cell nobody has forced yet? */
static bool lazy_unrealized(Clove *l) {
    while (l->as.lazy.done) {
        l = l->as.lazy.cached;
        if (l == NULL || l == NIL || l->tag != CLOVE_LAZY) return false;
    }
    return true;
}

static Clove *lazy_force(Clove *l) {
    if (l->as.lazy.done) {
        Clove *c = l->as.lazy.cached;
        return (c != NULL && c != NIL && c->tag == CLOVE_LAZY) ? lazy_resolve(l) : c;
    }
    /* re-entered while its own force is under way (thunk already called):
     * continue from where that walk has got to */
    if (l->as.lazy.thunk == NIL) return lazy_force(l->as.lazy.cached);
    /* ITERATIVE chain walk — one C frame total, not one per cell. A filter
     * whose predicate rejects a long stretch yields lazy-of-lazy chains
     * 100K+ deep ((first (filter #(= % 3000000) (iterate inc 0)))); the old
     * per-cell recursion needed ~90 bytes of C stack per link and died on
     * the 8 MB default stacks of macOS/Windows (Linux's raised rlimit hid it).
     * Each cell passed on the way is forwarded to the cell its thunk returned
     * (as Clojure's LazySeq.sval leaves it), so the head links to nothing
     * until the end: the cells behind the walk are garbage unless someone
     * else holds them (it used to link them all, and one rooted head kept a
     * 3M-element walk live). A thunk is dropped once called, as LazySeq
     * drops its fn. l itself stays undone throughout, with `cached` at the
     * walk's current cell, so a self-referential seq that re-enters its own
     * force (chunk-map* walking the tail) still sees it as unrealized. */
    Clove *cur = l, *r;
    for (uint32_t steps = 1;; steps++) {
        /* every thunk runs at the same depth, and a spill slot only the
         * first few wrote can hold the head's env for the whole walk */
        if (steps <= 4 || (steps & 255) == 0) stack_scrub_small();
        Clove *th = cur->as.lazy.thunk;
        r = th->tag == CLOVE_VECTOR ? vec_seq_from(th, cur->as.lazy.vidx)
          : th->tag == CLOVE_TNODE ? sorted_iter_chunk(th, cur->as.lazy.state)
          : apply(gc_root_envs[0], th, NULL, 0);
        if (cur != l) {
            cur->as.lazy.cached = r;
            cur->as.lazy.done = true;
        }
        cur->as.lazy.thunk = NIL;   /* called: its closure may go */
        cur->as.lazy.state = NULL;
        if (r == NULL || r == NIL || r->tag != CLOVE_LAZY) break;
        if (r->as.lazy.done) { r = lazy_force(r); break; }
        l->as.lazy.cached = r;      /* in progress: where the walk is */
        cur = r;
    }
    l->as.lazy.cached = r;
    l->as.lazy.done = true;
    l->as.lazy.thunk = NIL;
    l->as.lazy.state = NULL;
    return r;
}

/* Single-step seq: force AT MOST the head cell. Returns NIL or a cons whose
 * tail may itself be lazy. This is what keeps pipelines lazy. */
static Clove *seq1(Clove *v) {
    for (;;) {
        if (v == NULL || v == NIL || v->tag == CLOVE_EMPTY) return NIL;
        if (v->tag == CLOVE_LIST) return v;
        if (v->tag == CLOVE_LAZY) { v = lazy_force(v); continue; }
        if (v->tag == CLOVE_VECTOR) return vec_seq_from(v, 0);
        if (v->tag == CLOVE_SORTED) return sorted_seq(v, false);
        return to_seq(v);  /* finite collections materialize */
    }
}

/* Like seq1, but advances the caller's GC root slot as it forces, so a long
 * lazy chain doesn't stay pinned by its head. *slot must be a live root (a
 * vstack arg slot): a single-pass consumer (first/count/reduce/nth/…) walks
 * with seq1_slot(&argv[i]) instead of seq1(argv[i]) and the realized prefix
 * is collected behind it — O(1) live set instead of O(n). */
static Clove *seq1_slot(Clove **slot) {
    Clove *v = *slot;
    for (;;) {
        if (v == NULL || v == NIL || v->tag == CLOVE_EMPTY) return NIL;
        if (v->tag == CLOVE_LIST) { *slot = v; return v; }
        if (v->tag == CLOVE_LAZY) {
            *slot = v;             /* keep the cell being forced rooted... */
            v = lazy_force(v);     /* ...then advance: the old head drops */
            continue;
        }
        *slot = v;
        if (v->tag == CLOVE_VECTOR) return vec_seq_from(v, 0);
        if (v->tag == CLOVE_SORTED) return sorted_seq(v, false);
        return to_seq(v);
    }
}

/* Normalize any seqable to a FULLY REALIZED plain list (eager consumers).
 * Plain lists pass through untouched unless a lazy tail hides inside. */
/* java.util collections (ArrayList., HashMap., ...) are atoms over a
 * persistent coll, tagged {:clove/jcoll true}: seq/count/=/print see the
 * contents, as the JVM's Iterable/Collection interop does. */
static bool is_jcoll(Clove *v) {
    Clove *f;
    return v != NULL && v != NIL && v->tag == CLOVE_ATOM && v->meta && v->meta->tag == CLOVE_MAP &&
           map_find(v->meta, mk_kw(intern("clove/jcoll", 11)), &f) && f != NIL && f != FALSE;
}

static Clove *to_seq(Clove *v) {
    if (v == NIL || v->tag == CLOVE_EMPTY) return NIL;
    if (v->tag == CLOVE_ATOM && is_jcoll(v)) return to_seq(v->as.atom.value);
    if (v->tag == CLOVE_LAZY || v->tag == CLOVE_LIST) {
        if (v->tag == CLOVE_LIST) {  /* fast path: no lazy tails => as-is */
            Clove *l = v;
            while (l->tag == CLOVE_LIST) l = l->as.cons.tail;
            if (l == NIL) return v;
        }
        Clove *out = NIL, **t = &out;
        for (Clove *s = seq1(v); s != NIL; s = seq1(s->as.cons.tail)) {
            *t = mk_cons(s->as.cons.head, NIL);
            t = &(*t)->as.cons.tail;
        }
        return out;
    }
    if (v->tag == CLOVE_VECTOR || v->tag == CLOVE_TVEC) {  /* arrays seq too */
        Clove *out = NIL, **t = &out;
        for (size_t i = 0; i < vec_len(v); i++) {
            *t = mk_cons(vec_nth(v, i), NIL);
            t = &(*t)->as.cons.tail;
        }
        return out;
    }
    if (v->tag == CLOVE_IARRAY) {
        Clove *out = NIL, **t = &out;
        for (uint32_t i = 0; i < v->as.iarr.n; i++) {
            *t = mk_cons(iarr_get(v, i), NIL);
            t = &(*t)->as.cons.tail;
        }
        return out;
    }
    if (v->tag == CLOVE_STRING) {
        /* Strings seq into chars by CODEPOINT (UTF-8 decoded). */
        Clove *out = NIL, **t = &out;
        const char *p = v->as.str, *end = v->as.str + v->as.strx.nbytes;
        while (p < end) {
            *t = mk_cons(mk_char(utf8_next(&p)), NIL);
            t = &(*t)->as.cons.tail;
        }
        return out;
    }
    if (v->tag == CLOVE_SORTED) return sorted_entry_list(v);
    if (v->tag == CLOVE_SET) return set_element_list(v);
    if (v->tag == CLOVE_MAP) {
        /* A deftype implementing Seqable (its own `seq` method, e.g. instaparse's
         * AutoFlattenSeq): use it instead of seqing the field map. */
        Clove *sq;
        if (dispatch_deftype_method(gc_root_envs[0], v, "seq", NULL, 0, &sq))
            /* seq1, not to_seq: the seq method may return an INFINITE lazy seq
             * (e.g. an Emmy power series' coefficients); keep it lazy rather
             * than realizing the whole thing here. */
            return (sq == NIL || sq == v) ? NIL : seq1(sq);
        /* Maps seq into [k v] entry vectors. */
        Clove *out = NIL, **t = &out;
        for (Clove *e = map_entry_list(v); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
            Clove *entry_items[2] = { e->as.cons.head->as.cons.head, e->as.cons.head->as.cons.tail };
            *t = mk_cons(mk_vector(entry_items, 2), NIL);
            t = &(*t)->as.cons.tail;
        }
        return out;
    }
    clove_error("don't know how to make a seq from %s", val_desc(v));
    return NIL;
}

static Clove *prim_map(CloveEnv *env, Clove **argv, int nargs) {
    Clove *f = argv[0];
    Clove *seq = to_seq(argv[1]);
    Clove *out = NIL, **t = &out;
    for (Clove *l = seq; l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
        *t = mk_cons(apply(env, f, &l->as.cons.head, 1), NIL);
        t = &(*t)->as.cons.tail;
    }
    return out;
}

static Clove *prim_filter(CloveEnv *env, Clove **argv, int nargs) {
    Clove *f = argv[0];
    Clove *seq = to_seq(argv[1]);
    Clove *out = NIL, **t = &out;
    for (Clove *l = seq; l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
        if (is_truthy(apply(env, f, &l->as.cons.head, 1))) {
            *t = mk_cons(l->as.cons.head, NIL);
            t = &(*t)->as.cons.tail;
        }
    }
    return out;
}

static Clove *prim_reduce(CloveEnv *env, Clove **argv, int nargs) {
    /* (reduce f coll) or (reduce f init coll) */
    Clove *f = argv[0];
    {   /* a reify/deftype implementing IReduce reduces itself (specter's
         * traverse-all returns one); records without a `reduce` fall through */
        Clove *coll = nargs < 3 ? argv[1] : argv[2];
        if (coll != NIL && coll->tag == CLOVE_MAP) {
            Clove *out, *a[2] = { f, nargs < 3 ? NIL : argv[1] };
            if (dispatch_deftype_method(env, coll, "reduce", a, nargs < 3 ? 1 : 2, &out))
                return out;
        }
    }
    Clove *acc;
    Clove **slot;                           /* the input-seq arg: advanced as we
                                              walk so the head isn't pinned */
    if (nargs < 3) {
        slot = &argv[1];
        Clove *s = seq1_slot(slot);         /* lazy cursor: no realization */
        if (s == NIL) return apply(env, f, NULL, 0);  /* (reduce f []) => (f) */
        acc = s->as.cons.head;
        *slot = s->as.cons.tail;
    } else {
        acc = argv[1];
        slot = &argv[2];
    }
    for (Clove *l = seq1_slot(slot); l != NIL; *slot = l->as.cons.tail, l = seq1_slot(slot)) {
        Clove *two[2] = {acc, l->as.cons.head};
        acc = apply(env, f, two, 2);
        /* (reduced x) terminates early — works on infinite seqs now */
        if (acc != NIL && acc->tag == CLOVE_LIST &&
            acc->as.cons.head->tag == CLOVE_SYMBOL &&
            acc->as.cons.head->as.sym == intern("**reduced**", 11))
            return acc->as.cons.tail->as.cons.head;
    }
    return acc;
}

static Clove *prim_range(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    size_t n = (size_t)nargs;
    /* Element type follows start/step promotion only (JVM Range adds per
     * element): a double end just bounds an integer range, and an integer
     * start stays an integer as the first element of a double-step range. */
    Clove *sv = n >= 2 ? argv[0] : NIL, *stv = n >= 3 ? argv[2] : NIL;
    bool flt = (sv != NIL && sv->tag == CLOVE_DOUBLE) ||
               (stv != NIL && stv->tag == CLOVE_DOUBLE);
    if (flt) {
        double start = as_num(argv[0]), end = as_num(argv[1]);
        double step = n >= 3 ? as_num(argv[2]) : 1;
        if (step == 0) clove_error("range: step must be nonzero");
        Clove *out = NIL, **t = &out;
        bool first = true;
        for (double i = start; step > 0 ? i < end : i > end; i += step) {
            Clove *e = (first && sv->tag != CLOVE_DOUBLE) ? sv : mk_double(i);
            first = false;
            *t = mk_cons(e, NIL); t = &(*t)->as.cons.tail;
        }
        return out;
    }
    int64_t start = 0, step = 1;
    Clove *ev = n == 1 ? argv[0] : argv[1];
    if (n >= 2) {
        start = as_int(argv[0], "range");
        if (n >= 3) step = as_int(argv[2], "range");
    }
    if (step == 0) clove_error("range: step must be nonzero");
    Clove *out = NIL, **t = &out;
    if (ev != NIL && ev->tag == CLOVE_DOUBLE) {   /* double end only bounds */
        double end = ev->as.d;
        for (int64_t i = start; step > 0 ? (double)i < end : (double)i > end; i += step) {
            *t = mk_cons(mk_int(i), NIL); t = &(*t)->as.cons.tail;
        }
    } else {
        int64_t end = as_int(ev, "range");
        for (int64_t i = start; step > 0 ? i < end : i > end; i += step) {
            *t = mk_cons(mk_int(i), NIL); t = &(*t)->as.cons.tail;
        }
    }
    return out;
}

/* (clove/range-chunk* start end step n) => [strict-list-of-up-to-n next-start].
 * end == nil means an unbounded range. Backs the lazy, chunked `range` so that
 * streaming consumers keep only ~32 elements live (the eager builder above held
 * the whole range, inflating GC and peak memory). */
static Clove *prim_range_chunk(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *sv = argv[0], *ev = argv[1], *stv = argv[2];
    int64_t cnt = as_int(argv[3], "range");
    bool inf = (ev == NIL);
    /* Element type follows start/step promotion only (JVM Range adds per
     * element): a double end just bounds an integer range, and an integer
     * start stays an integer as the first element of a double-step range
     * (the carried next-start is a double from then on). */
    bool flt = sv->tag == CLOVE_DOUBLE || stv->tag == CLOVE_DOUBLE;
    Clove *out = NIL, **t = &out, *next;
    if (flt) {
        double i = as_num(sv), end = inf ? 0 : as_num(ev), step = as_num(stv);
        if (step == 0) clove_error("range: step must be nonzero");
        bool first = true;
        for (; cnt > 0 && (inf || (step > 0 ? i < end : i > end)); cnt--, i += step) {
            Clove *e = (first && sv->tag != CLOVE_DOUBLE) ? sv : mk_double(i);
            first = false;
            *t = mk_cons(e, NIL); t = &(*t)->as.cons.tail;
        }
        next = mk_double(i);
    } else if (!inf && ev->tag == CLOVE_DOUBLE) {
        int64_t i = as_int(sv, "range"), step = as_int(stv, "range");
        double end = ev->as.d;
        if (step == 0) clove_error("range: step must be nonzero");
        for (; cnt > 0 && (step > 0 ? (double)i < end : (double)i > end); cnt--, i += step) {
            *t = mk_cons(mk_int(i), NIL); t = &(*t)->as.cons.tail;
        }
        next = mk_int(i);
    } else {
        int64_t i = as_int(sv, "range"), end = inf ? 0 : as_int(ev, "range"), step = as_int(stv, "range");
        if (step == 0) clove_error("range: step must be nonzero");
        for (; cnt > 0 && (inf || (step > 0 ? i < end : i > end)); cnt--, i += step) {
            *t = mk_cons(mk_int(i), NIL); t = &(*t)->as.cons.tail;
        }
        next = mk_int(i);
    }
    Clove *pair[2] = {out, next};
    return mk_vector(pair, 2);
}

/* (clove/repeat-chunk* x n) => a strict list of n copies of x. Backs the lazy,
 * chunked repeat so (vec (repeat n x)) doesn't pay per-element lazy overhead. */
static Clove *prim_repeat_chunk(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *x = argv[0];
    int64_t n = as_int(argv[1], "repeat");
    Clove *out = NIL, **t = &out;
    for (; n > 0; n--) { *t = mk_cons(x, NIL); t = &(*t)->as.cons.tail; }
    return out;
}

/* (clove/repeatedly-chunk* f n) => a strict list of n calls to (f) — skips the
 * map+wrapper layer of the old (map (fn [_] (f)) (range n)). */
static Clove *prim_repeatedly_chunk(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    Clove *f = argv[0];
    int64_t n = as_int(argv[1], "repeatedly");
    Clove *out = NIL, **t = &out;
    for (; n > 0; n--) {
        Clove *v = apply(env, f, NULL, 0);
        *t = mk_cons(v, NIL); t = &(*t)->as.cons.tail;
    }
    return out;
}

static Clove *prim_take(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int64_t n = as_int(argv[0], "take");
    Clove *seq = to_seq(argv[1]);
    Clove *out = NIL, **t = &out;
    for (Clove *l = seq; n-- > 0 && l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
        *t = mk_cons(l->as.cons.head, NIL);
        t = &(*t)->as.cons.tail;
    }
    return out;
}

static Clove *prim_drop(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int64_t n = as_int(argv[0], "drop");
    Clove *seq = to_seq(argv[1]);
    while (n-- > 0 && seq != NIL && seq->tag == CLOVE_LIST) seq = seq->as.cons.tail;
    return seq;
}

static Clove *prim_reverse(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *out = NIL;
    bool any = false;
    for (Clove *l = to_seq(argv[0]); l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
        { out = mk_cons(l->as.cons.head, out); any = true; }
    return any ? out : EMPTY;   /* (reverse []) => () */
}

static Clove *prim_last(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *r = NIL;
    for (Clove *l = to_seq(argv[0]); l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
        r = l->as.cons.head;
    return r;
}

static Clove *prim_concat(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *out = NIL, **t = &out;
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        for (Clove *l = to_seq(argv[ai_]); l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
            *t = mk_cons(l->as.cons.head, NIL);
            t = &(*t)->as.cons.tail;
        }
    }
    return out;
}

static Clove *prim_gensym(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    const char *prefix = "G__";
    if (nargs > 0 && argv[0]->tag == CLOVE_STRING)
        prefix = argv[0]->as.str;
    SBuf sb = {0};
    sb_printf(&sb, "%s%d", prefix, gensym_counter++);
    const char *nm = intern(sb.data, sb.len);
    free(sb.data);
    return mk_sym(nm);
}

static Clove *prim_seq(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *s = seq1(argv[0]);
    return s == NIL ? NIL : s;  /* (seq []) => nil, matching Clojure */
}

static Clove *prim_seq_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    return mk_bool(v != NIL && (v->tag == CLOVE_LIST || v->tag == CLOVE_LAZY ||
                                v->tag == CLOVE_EMPTY));
}

/* ───── Regex engine ─────────────────────────────────────────────────── */

/* Backtracking matcher with Java's syntax for the common constructs:
 * literals, . ^ $ \A \z \Z \b \B, classes [abc] [a-z] [^...] with nested
 * classes and && intersection, \d \w \s \h \v and their negations,
 * \p{..}/\P{..} (POSIX names ASCII-only like Java; L Lu Ll N approximate
 * Unicode by script ranges), escapes \t \n \r \f \a \e \cX \0ooo \xHH
 * \x{h..} \uHHHH, \Q..\E, groups ( ) (?: ) (?<name> ) (?> ), lookahead
 * (?= ) (?! ), lookbehind (?<= ) (?<! ), backrefs \1..\9, inline flags (?imsx-imsx) and scoped
 * (?i:X), quantifiers * + ? {n} {n,} {n,m} with lazy and possessive forms.
 * Unsupported constructs (\k<name>, \G, \R, ...) are a loud
 * error rather than a silent non-match.
 *
 * A quantified single-character atom becomes one RX_REP node that scans
 * forward in a loop and backs off one char at a time, so x*, \w+ and .*
 * neither recurse per character nor spend the backtracking budget per
 * character. Other quantified atoms desugar: X+ => X X*, X? => ALT(X,
 * empty), X{n,m} => copies; only star is a real loop, guarded against
 * empty-match cycles. */

enum { RX_CHAR, RX_ANY, RX_CLASS, RX_BOL, RX_EOL, RX_STAR, RX_LOOP,
       RX_ALT, RX_JOIN, RX_GS, RX_GE, RX_LA, RX_BACKREF, RX_WB, RX_REP, RX_ATOMIC,
       RX_LB, RX_LBEND };

/* flags, per node: RXF_DOTALL (?s) . matches line ends, RXF_ICASE (?i)
 * ASCII case-insensitive, RXF_MULTI (?m) ^/$ at line breaks */
#define RXF_DOTALL 1
#define RXF_ICASE  2
#define RXF_MULTI  4

typedef struct Rx Rx;
#define RX_MAX_URANGES 6
#define RX_MAX_PROPS 4
struct Rx {
    uint8_t type;
    bool lazy;
    bool neg;                  /* class: complement; LA/LB: negative; WB: \B */
    bool possessive;           /* RX_REP: never back off */
    uint8_t flags;             /* RXF_* in force where the node was parsed */
    uint8_t nur, nprop;
    uint8_t props[RX_MAX_PROPS];  /* class: property ids, | 0x80 when negated */
    int32_t cp;                /* RX_CHAR: the codepoint; BOL/EOL: anchor kind */
    int group;
    int min, max;              /* RX_REP bounds, RX_LB width; max < 0: unbounded */
    uint8_t bits[32];          /* class member set for codepoints < 256 */
    int32_t ur[RX_MAX_URANGES * 2];  /* class: [lo,hi] pairs past 255 */
    Rx *next, *child, *alt, *owner;  /* class: child = nested classes (linked
                                      * by alt), owner = && operand */
    const char *last;          /* star: last entry position (cycle guard);
                                * LB: where the child must end */
};

#define RX_MAX_NODES 1024
#define RX_MAX_GROUPS 32

typedef struct {
    const char *p;             /* parse cursor */
    Rx *pool;
    int npool;
    int ngroups;
    int flags;                 /* RXF_* in force at the cursor */
} RxC;

typedef struct { Rx *h, *t; } RxChain;

static Rx *rx_node(RxC *c, int type) {
    if (c->npool >= RX_MAX_NODES) clove_error("regex too complex");
    Rx *r = &c->pool[c->npool++];
    memset(r, 0, sizeof *r);
    r->type = (uint8_t)type;
    r->flags = (uint8_t)c->flags;
    return r;
}

static void rx_bit(Rx *r, unsigned char ch) { r->bits[ch >> 3] |= (uint8_t)(1u << (ch & 7)); }
/* a nested class unioned into r */
static Rx *rx_subclass(RxC *c, Rx *r, bool neg) {
    Rx *u = rx_node(c, RX_CLASS);
    u->neg = neg;
    u->alt = r->child; r->child = u;
    return u;
}
static void rx_range(RxC *c, Rx *r, int32_t lo, int32_t hi) {
    if (hi < lo) clove_error("regex: illegal character range");
    for (; lo <= hi && lo < 256; lo++) rx_bit(r, (unsigned char)lo);
    if (lo > hi) return;
    while (r->nur >= RX_MAX_URANGES) {          /* full: spill into a nested class */
        Rx *u = r->child;
        r = (u && !u->neg && u->nur < RX_MAX_URANGES) ? u : rx_subclass(c, r, false);
    }
    r->ur[r->nur * 2] = lo;
    r->ur[r->nur * 2 + 1] = hi;
    r->nur++;
}

/* Unicode-ish properties for \p{..}: ASCII exact, beyond that by script
 * blocks (there are no Unicode tables in clove). */
enum { RXP_L = 1, RXP_LU, RXP_LL, RXP_N };
static bool rx_prop(int prop, int32_t cp) {
    bool up, lo;
    if (cp < 0x80) {
        switch (prop) {
            case RXP_L:  return isalpha(cp);
            case RXP_LU: return isupper(cp);
            case RXP_LL: return islower(cp);
            default:     return isdigit(cp);
        }
    }
    if (prop == RXP_N)
        return cp == 0xB2 || cp == 0xB3 || cp == 0xB9 || (cp >= 0xBC && cp <= 0xBE) ||
               (cp >= 0x660 && cp <= 0x669) || (cp >= 0x6F0 && cp <= 0x6F9) ||
               (cp >= 0x966 && cp <= 0x96F) || (cp >= 0x2070 && cp <= 0x2079) ||
               (cp >= 0x2080 && cp <= 0x2089) || (cp >= 0x2150 && cp <= 0x2189) ||
               (cp >= 0x2460 && cp <= 0x249B) || (cp >= 0xFF10 && cp <= 0xFF19);
    /* cased letters: Latin-1, Latin Extended-A/B (even = upper, mostly), Greek, Cyrillic */
    if (cp >= 0xC0 && cp <= 0xFF && cp != 0xD7 && cp != 0xF7) { up = cp < 0xDF; lo = !up; }
    else if (cp >= 0x100 && cp <= 0x24F) { up = !(cp & 1); lo = cp & 1; if (cp >= 0x139 && cp <= 0x148) { up = cp & 1; lo = !up; } }
    else if ((cp >= 0x391 && cp <= 0x3AB) || cp == 0x386 || (cp >= 0x388 && cp <= 0x38F)) { up = true; lo = false; }
    else if (cp >= 0x3AC && cp <= 0x3CE) { up = false; lo = true; }
    else if (cp >= 0x400 && cp <= 0x42F) { up = true; lo = false; }
    else if (cp >= 0x430 && cp <= 0x45F) { up = false; lo = true; }
    else if (cp >= 0x460 && cp <= 0x52F) { up = !(cp & 1); lo = cp & 1; }
    else if (cp >= 0x1E00 && cp <= 0x1EFF) { up = !(cp & 1); lo = cp & 1; }
    else if (cp >= 0xFF21 && cp <= 0xFF3A) { up = true; lo = false; }
    else if (cp >= 0xFF41 && cp <= 0xFF5A) { up = false; lo = true; }
    else {
        up = lo = false;
        if (prop == RXP_L)   /* uncased scripts */
            return cp == 0xAA || cp == 0xB5 || cp == 0xBA || (cp >= 0x250 && cp <= 0x2AF) ||
                   (cp >= 0x3D0 && cp <= 0x3FF) || (cp >= 0x531 && cp <= 0x587) ||
                   (cp >= 0x5D0 && cp <= 0x5EA) || (cp >= 0x620 && cp <= 0x64A) ||
                   (cp >= 0x904 && cp <= 0x939) || (cp >= 0xE01 && cp <= 0xE30) ||
                   (cp >= 0x10A0 && cp <= 0x10FF) || (cp >= 0x1100 && cp <= 0x11FF) ||
                   (cp >= 0x1F00 && cp <= 0x1FFF) || (cp >= 0x3041 && cp <= 0x3096) ||
                   (cp >= 0x30A1 && cp <= 0x30FA) || (cp >= 0x3400 && cp <= 0x4DBF) ||
                   (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
                   (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F);
    }
    return prop == RXP_L ? (up || lo) : prop == RXP_LU ? up : lo;
}

static bool rx_class_test(const Rx *r, int32_t cp, int flags);
/* class membership before r's own complement is applied */
static bool rx_class_raw(const Rx *r, int32_t cp) {
    bool in = cp < 256 && ((r->bits[cp >> 3] >> (cp & 7)) & 1);
    for (int i = 0; !in && i < r->nur; i++)
        in = cp >= r->ur[i * 2] && cp <= r->ur[i * 2 + 1];
    for (int i = 0; !in && i < r->nprop; i++)
        in = rx_prop(r->props[i] & 0x7F, cp) != ((r->props[i] & 0x80) != 0);
    for (const Rx *u = r->child; !in && u; u = u->alt)
        in = rx_class_test(u, cp, 0);
    if (in && r->owner) in = rx_class_test(r->owner, cp, 0);
    return in;
}
static bool rx_class_test(const Rx *r, int32_t cp, int flags) {
    bool in = rx_class_raw(r, cp);
    if (!in && (flags & RXF_ICASE) && cp < 0x80 && isalpha(cp))
        in = rx_class_raw(r, islower(cp) ? toupper(cp) : tolower(cp));
    return in != r->neg;
}

/* \d \w \s \h \v (lower case) into r; upper case is the complement, as a
 * nested class. */
static void rx_shorthand(RxC *c, Rx *r, char e) {
    if (isupper((unsigned char)e)) { r = rx_subclass(c, r, true); e = (char)tolower(e); }
    switch (e) {
        case 'd': rx_range(c, r, '0', '9'); break;
        case 'w': rx_range(c, r, '0', '9'); rx_range(c, r, 'a', 'z');
                  rx_range(c, r, 'A', 'Z'); rx_bit(r, '_'); break;
        case 's': rx_range(c, r, '\t', '\r'); rx_bit(r, ' '); break;
        case 'h': rx_bit(r, ' '); rx_bit(r, '\t'); rx_bit(r, 0xA0); rx_range(c, r, 0x1680, 0x1680);
                  rx_range(c, r, 0x180E, 0x180E); rx_range(c, r, 0x2000, 0x200A);
                  rx_range(c, r, 0x202F, 0x202F); rx_range(c, r, 0x205F, 0x205F);
                  rx_range(c, r, 0x3000, 0x3000); break;
        case 'v': rx_range(c, r, '\n', '\r'); rx_bit(r, 0x85); rx_range(c, r, 0x2028, 0x2029); break;
    }
}

/* \p{Name} / \P{Name} / \pL into r */
static void rx_property(RxC *c, Rx *r, bool neg) {
    char name[32]; size_t n = 0;
    if (*c->p == '{') {
        c->p++;
        while (*c->p && *c->p != '}' && n < sizeof name - 1) name[n++] = *c->p++;
        if (*c->p != '}') clove_error("regex: bad \\p{...} property");
        c->p++;
    } else if (*c->p) name[n++] = *c->p++;
    name[n] = '\0';
    const char *nm = name;
    if (!strncmp(nm, "Is", 2)) nm += 2;
    int prop = 0;
    if (!strcmp(nm, "L") || !strcmp(nm, "Letter") || !strcmp(nm, "Alphabetic")) prop = RXP_L;
    else if (!strcmp(nm, "Lu") || !strcmp(nm, "Uppercase")) prop = RXP_LU;
    else if (!strcmp(nm, "Ll") || !strcmp(nm, "Lowercase")) prop = RXP_LL;
    else if (!strcmp(nm, "N") || !strcmp(nm, "Nd") || (!strcmp(nm, "Digit") && nm != name)) prop = RXP_N;
    if (prop) {
        if (r->nprop >= RX_MAX_PROPS) r = rx_subclass(c, r, false);
        r->props[r->nprop++] = (uint8_t)(prop | (neg ? 0x80 : 0));
        return;
    }
    /* POSIX classes: ASCII only, as in Java */
    Rx *t = neg ? rx_subclass(c, r, true) : r;
    if (!strcmp(nm, "Lower")) rx_range(c, t, 'a', 'z');
    else if (!strcmp(nm, "Upper")) rx_range(c, t, 'A', 'Z');
    else if (!strcmp(nm, "ASCII")) rx_range(c, t, 0, 0x7F);
    else if (!strcmp(nm, "Alpha")) { rx_range(c, t, 'a', 'z'); rx_range(c, t, 'A', 'Z'); }
    else if (!strcmp(nm, "Digit")) rx_range(c, t, '0', '9');
    else if (!strcmp(nm, "Alnum")) { rx_range(c, t, 'a', 'z'); rx_range(c, t, 'A', 'Z'); rx_range(c, t, '0', '9'); }
    else if (!strcmp(nm, "Punct")) { for (int i = 0x21; i < 0x7F; i++) if (ispunct(i)) rx_bit(t, (unsigned char)i); }
    else if (!strcmp(nm, "Graph")) rx_range(c, t, 0x21, 0x7E);
    else if (!strcmp(nm, "Print")) rx_range(c, t, 0x20, 0x7E);
    else if (!strcmp(nm, "Blank")) { rx_bit(t, ' '); rx_bit(t, '\t'); }
    else if (!strcmp(nm, "Cntrl")) { rx_range(c, t, 0, 0x1F); rx_bit(t, 0x7F); }
    else if (!strcmp(nm, "XDigit")) { rx_range(c, t, '0', '9'); rx_range(c, t, 'a', 'f'); rx_range(c, t, 'A', 'F'); }
    else if (!strcmp(nm, "Space")) { rx_range(c, t, '\t', '\r'); rx_bit(t, ' '); }
    else clove_error("regex: unsupported property \\p{%s}", name);
}

static int rx_hexval(char h) {
    return (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10
         : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
}
static int32_t rx_hex(RxC *c, int ndig) {
    int32_t v = 0;
    for (int k = 0; k < ndig; k++) {
        int d = rx_hexval(*c->p);
        if (d < 0) clove_error("regex: illegal hexadecimal escape sequence");
        v = v * 16 + d; c->p++;
    }
    return v;
}

/* The escape after a backslash (c->p is past it): a single character
 * returns its codepoint; a class escape (\d \W \p{L} ...) goes into `set`
 * and returns -1. Anchors and backrefs are handled by the caller. */
static int32_t rx_escape(RxC *c, Rx *set) {
    char e = *c->p;
    if (!e) clove_error("regex: trailing backslash");
    c->p++;
    switch (e) {
        case 'd': case 'w': case 's': case 'h': case 'v':
        case 'D': case 'W': case 'S': case 'H': case 'V':
            rx_shorthand(c, set, e); return -1;
        case 'p': case 'P': rx_property(c, set, e == 'P'); return -1;
        case 't': return '\t';
        case 'n': return '\n';
        case 'r': return '\r';
        case 'f': return '\f';
        case 'a': return 7;
        case 'e': return 27;
        case 'c': if (!*c->p) clove_error("regex: \\c needs a character"); return *c->p++ ^ 64;
        case '0': {
            int32_t v = 0; int k = 0;
            while (k < 3 && *c->p >= '0' && *c->p <= '7' && v * 8 + (*c->p - '0') <= 0377) { v = v * 8 + (*c->p++ - '0'); k++; }
            if (!k) clove_error("regex: illegal octal escape sequence");
            return v;
        }
        case 'x':
            if (*c->p == '{') {
                c->p++;
                int32_t v = 0; int k = 0;
                while (rx_hexval(*c->p) >= 0 && k < 8) { v = v * 16 + rx_hexval(*c->p++); k++; }
                if (!k || *c->p != '}' || v > 0x10FFFF) clove_error("regex: illegal hexadecimal escape sequence");
                c->p++;
                return v;
            }
            return rx_hex(c, 2);
        case 'u': {
            int32_t v = rx_hex(c, 4);
            if (v >= 0xD800 && v <= 0xDBFF && c->p[0] == '\\' && c->p[1] == 'u') {
                const char *save = c->p;
                c->p += 2;
                int32_t lo = rx_hex(c, 4);
                if (lo >= 0xDC00 && lo <= 0xDFFF) return 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                c->p = save;
            }
            return v;
        }
    }
    if ((unsigned char)e >= 0x80) { c->p--; return utf8_next(&c->p); }
    if (isalnum((unsigned char)e)) clove_error("regex: unsupported escape \\%c", e);
    return (unsigned char)e;                     /* \. \* \\ \- ... */
}

/* A [...] class; c->p is at the '['. */
static Rx *rx_parse_class(RxC *c);
static void rx_class_items(RxC *c, Rx *r) {
    bool first = true;
    while (*c->p && (*c->p != ']' || first)) {
        first = false;
        if (c->p[0] == '&' && c->p[1] == '&') {  /* intersect with the rest */
            c->p += 2;
            Rx *rhs = rx_node(c, RX_CLASS);
            rx_class_items(c, rhs);
            r->owner = rhs;
            return;
        }
        if (*c->p == '[') {
            Rx *u = rx_parse_class(c);
            u->alt = r->child; r->child = u;
            continue;
        }
        int32_t lo;
        if (*c->p == '\\') {
            c->p++;
            if (*c->p == 'b' || *c->p == 'B') clove_error("regex: \\%c is not allowed in a class", *c->p);
            lo = rx_escape(c, r);
            if (lo < 0) continue;
        } else lo = utf8_next(&c->p);
        if (*c->p == '-' && c->p[1] && c->p[1] != ']' && c->p[1] != '[') {
            c->p++;                                   /* consume '-' */
            int32_t hi;
            if (*c->p == '\\') { c->p++; hi = rx_escape(c, r); if (hi < 0) clove_error("regex: illegal character range"); }
            else hi = utf8_next(&c->p);
            rx_range(c, r, lo, hi);
        } else rx_range(c, r, lo, lo);
    }
}
static Rx *rx_parse_class(RxC *c) {
    c->p++;
    Rx *r = rx_node(c, RX_CLASS);
    if (*c->p == '^') { r->neg = true; c->p++; }
    rx_class_items(c, r);
    if (*c->p != ']') clove_error("regex: missing ]");
    c->p++;
    return r;
}

static RxChain rx_parse_alt(RxC *c);

#define RX_INF (1 << 30)
static int rx_wadd(int a, int b) { return a >= RX_INF - b ? RX_INF : a + b; }
/* Bounds on the codepoints a chain consumes. *hi may be too wide, never too
 * narrow: RX_LB tries no start outside them. */
static void rx_width(const Rx *r, int *lo, int *hi) {
    *lo = *hi = 0;
    for (; r; r = r->next) {
        int a = 0, b = 0;
        switch (r->type) {
            case RX_CHAR: case RX_ANY: case RX_CLASS: a = b = 1; break;
            case RX_REP: a = r->min; b = r->max < 0 ? RX_INF : r->max; break;
            case RX_STAR: case RX_BACKREF: b = RX_INF; break;
            case RX_ATOMIC: rx_width(r->child, &a, &b); break;
            case RX_ALT: {
                int a2, b2;
                rx_width(r->child, &a, &b);
                rx_width(r->alt, &a2, &b2);
                if (a2 < a) a = a2;
                if (b2 > b) b = b2;
                break;
            }
            default: break;   /* zero-width; JOIN, LOOP and LBEND have no next */
        }
        *lo = rx_wadd(*lo, a);
        *hi = rx_wadd(*hi, b);
    }
}

/* One atom: a single char-matcher, class, group, or anchor. */
static RxChain rx_parse_atom(RxC *c) {
    RxChain ch = {NULL, NULL};
    char c0 = *c->p;
    if (c0 == '(') {
        c->p++;
        int saved_flags = c->flags;
        if (c->p[0] == '?') {
            char k = c->p[1];
            if (k == '=' || k == '!' || k == '>') {
                /* lookahead (?=X) (?!X), atomic (?>X): a sub-match */
                c->p += 2;
                RxChain inner = rx_parse_alt(c);
                c->flags = saved_flags;
                if (*c->p != ')') clove_error("regex: missing )");
                c->p++;
                Rx *la = rx_node(c, k == '>' ? RX_ATOMIC : RX_LA);
                la->neg = k == '!';
                la->child = inner.h;   /* tail's next stays NULL: bare sub-match */
                ch.h = ch.t = la;
                return ch;
            }
            if (k == '<' && isalpha((unsigned char)c->p[2])) {   /* (?<name>X): numbered group */
                c->p += 2;
                while (isalnum((unsigned char)*c->p)) c->p++;
                if (*c->p != '>') clove_error("regex: bad named group");
                c->p++;
            } else if (k == '<' && (c->p[2] == '=' || c->p[2] == '!')) {   /* lookbehind */
                bool neg = c->p[2] == '!';
                c->p += 3;
                RxChain inner = rx_parse_alt(c);
                c->flags = saved_flags;
                if (*c->p != ')') clove_error("regex: missing )");
                c->p++;
                Rx *lb = rx_node(c, RX_LB), *end = rx_node(c, RX_LBEND);
                lb->neg = neg;
                end->owner = lb;
                lb->child = inner.h ? inner.h : end;
                if (inner.t) inner.t->next = end;
                rx_width(lb->child, &lb->min, &lb->max);
                if (lb->max >= RX_INF) lb->max = -1;
                ch.h = ch.t = lb;
                return ch;
            } else if (k == '<') {
                clove_error("regex: bad named group");
            } else {
                /* inline flags: (?imsx-imsx) for the rest of the group, (?i:X) scoped */
                const char *q = c->p + 1;
                bool off = false; int on_f = 0, off_f = 0;
                for (; *q && *q != ')' && *q != ':'; q++) {
                    int f = *q == 'i' ? RXF_ICASE : *q == 's' ? RXF_DOTALL : *q == 'm' ? RXF_MULTI : 0;
                    if (*q == '-') off = true;
                    else if (f) { if (off) off_f |= f; else on_f |= f; }
                    else if (!strchr("xuUd", *q))
                        clove_error("regex: unsupported construct (?%c", *q);
                }
                if (!*q) clove_error("regex: missing )");
                c->flags = (c->flags | on_f) & ~off_f;
                c->p = q + 1;
                if (*q == ')') return ch;   /* (?i): the flags stay for the rest of the group */
                RxChain inner = rx_parse_alt(c);
                c->flags = saved_flags;
                if (*c->p != ')') clove_error("regex: missing )");
                c->p++;
                return inner;
            }
        }
        if (c->ngroups >= RX_MAX_GROUPS) clove_error("regex: too many groups");
        int idx = c->ngroups++;
        RxChain inner = rx_parse_alt(c);
        c->flags = saved_flags;
        if (*c->p != ')') clove_error("regex: missing )");
        c->p++;
        Rx *gs = rx_node(c, RX_GS); gs->group = idx;
        Rx *ge = rx_node(c, RX_GE); ge->group = idx;
        gs->next = inner.h ? inner.h : ge;
        if (inner.t) inner.t->next = ge;
        ch.h = gs; ch.t = ge;
        return ch;
    }
    if (c0 == '[') {
        Rx *r = rx_parse_class(c);
        ch.h = ch.t = r;
        return ch;
    }
    Rx *r;
    if (c0 == '\\') {
        char e = c->p[1];
        if (e >= '1' && e <= '9') {                   /* \1..\9 backreference */
            c->p += 2;
            r = rx_node(c, RX_BACKREF); r->group = e - '0';
        } else if (e == 'b' || e == 'B') {            /* \b / \B word boundary */
            c->p += 2;
            r = rx_node(c, RX_WB); r->neg = (e == 'B');
        } else if (e == 'A') { c->p += 2; r = rx_node(c, RX_BOL); r->cp = 1; }
        else if (e == 'z') { c->p += 2; r = rx_node(c, RX_EOL); r->cp = 2; }
        else if (e == 'Z') { c->p += 2; r = rx_node(c, RX_EOL); r->cp = 1; }
        else {
            c->p++;
            Rx *set = rx_node(c, RX_CLASS);
            int32_t cp = rx_escape(c, set);
            if (cp >= 0) { set->type = RX_CHAR; set->cp = cp; }
            r = set;
        }
        ch.h = ch.t = r;
        return ch;
    }
    if (c0 == '.') { c->p++; r = rx_node(c, RX_ANY); }
    else if (c0 == '^') { c->p++; r = rx_node(c, RX_BOL); }
    else if (c0 == '$') { c->p++; r = rx_node(c, RX_EOL); }
    else if (c0 == '*' || c0 == '+' || c0 == '?') clove_error("regex: dangling meta character '%c'", c0);
    else { r = rx_node(c, RX_CHAR); r->cp = utf8_next(&c->p); }
    ch.h = ch.t = r;
    return ch;
}

/* Wrap a chain in a star node (child loops back via RX_LOOP). */
static RxChain rx_star(RxC *c, RxChain atom, bool lazy) {
    Rx *s = rx_node(c, RX_STAR);
    s->lazy = lazy;
    Rx *loop = rx_node(c, RX_LOOP);
    loop->owner = s;
    s->child = atom.h ? atom.h : loop;
    if (atom.t) atom.t->next = loop;
    RxChain ch = {s, s};
    return ch;
}

/* A chain run as one unit that is never backtracked into: (?>X), X*+ */
static RxChain rx_atomic(RxC *c, RxChain unit) {
    if (!unit.h) return unit;
    Rx *a = rx_node(c, RX_ATOMIC);
    a->child = unit.h;
    RxChain ch = {a, a};
    return ch;
}

static bool rx_single(RxChain a) {
    return a.h && a.h == a.t && !a.h->next &&
           (a.h->type == RX_CHAR || a.h->type == RX_ANY || a.h->type == RX_CLASS);
}

static RxChain rx_parse_cat(RxC *c) {
    RxChain out = {NULL, NULL};
    while (*c->p && *c->p != '|' && *c->p != ')') {
        const char *atom_src = c->p;
        int groups_before = c->ngroups;          /* group # at the atom's start */
        int flags_before = c->flags;
        RxChain atom = rx_parse_atom(c);
        int groups_after = c->ngroups;           /* ... and just after it */
        int flags_after = c->flags;
        char q = *c->p;
        RxChain unit = atom;
        int lo = -1, hi = -1;                    /* quantifier bounds; hi -1: open */
        if (q == '{' && c->p[1] >= '0' && c->p[1] <= '9') {
            c->p++;
            lo = 0;
            while (*c->p >= '0' && *c->p <= '9') { lo = lo * 10 + (*c->p++ - '0'); if (lo > 100000) clove_error("regex: {n,m} out of range"); }
            hi = lo;
            if (*c->p == ',') {
                c->p++;
                if (*c->p == '}') hi = -1;
                else {
                    hi = 0;
                    while (*c->p >= '0' && *c->p <= '9') { hi = hi * 10 + (*c->p++ - '0'); if (hi > 100000) clove_error("regex: {n,m} out of range"); }
                }
            }
            if (*c->p != '}') clove_error("regex: bad {n,m} quantifier");
            c->p++;
            if (hi >= 0 && hi < lo) clove_error("regex: {n,m} out of range");
        } else if (q == '*' || q == '+' || q == '?') {
            c->p++;
            lo = q == '+' ? 1 : 0;
            hi = q == '?' ? 1 : -1;
        }
        if (lo >= 0) {
            bool lazy = *c->p == '?', poss = *c->p == '+';
            if (lazy || poss) c->p++;
            const char *after = c->p;
            if (!atom.h) {
                /* (?i)* and friends: nothing to repeat */
            } else if (rx_single(atom)) {
                Rx *rep = rx_node(c, RX_REP);
                rep->child = atom.h; rep->min = lo; rep->max = hi;
                rep->lazy = lazy; rep->possessive = poss;
                unit.h = unit.t = rep;
            } else {
                /* X{lo,hi} => lo copies of X, then X* (open) or hi-lo optional
                 * copies. Copies re-parse the atom and REUSE its group numbers
                 * (the last iteration wins, like Java). */
                if (lo > 1000 || hi > 1000) clove_error("regex too complex: {n,m} on a group");
                RxChain seq = {NULL, NULL};
                int ncopies = hi < 0 ? lo + 1 : hi;
                for (int k = 0; k < ncopies; k++) {
                    RxChain copy;
                    if (k == 0) copy = atom;
                    else {
                        c->p = atom_src; c->ngroups = groups_before; c->flags = flags_before;
                        copy = rx_parse_atom(c);
                        c->ngroups = groups_after; c->flags = flags_after;
                    }
                    if (k >= lo && hi < 0) copy = rx_star(c, copy, lazy);
                    else if (k >= lo) {                   /* optional copy */
                        Rx *a = rx_node(c, RX_ALT);
                        Rx *j1 = rx_node(c, RX_JOIN); j1->owner = a;
                        Rx *j2 = rx_node(c, RX_JOIN); j2->owner = a;
                        if (copy.t) copy.t->next = j1;
                        Rx *xbranch = copy.h ? copy.h : j1;
                        a->child = lazy ? j2 : xbranch;   /* lazy prefers the empty branch */
                        a->alt   = lazy ? xbranch : j2;
                        copy.h = copy.t = a;
                    }
                    if (!seq.h) seq = copy;
                    else if (copy.h) { seq.t->next = copy.h; seq.t = copy.t; }
                }
                unit = poss ? rx_atomic(c, seq) : seq;
            }
            c->p = after;
        }
        if (!unit.h) continue;
        if (!out.h) out = unit;
        else { out.t->next = unit.h; out.t = unit.t; }
    }
    return out;
}

static RxChain rx_parse_alt(RxC *c) {
    RxChain left = rx_parse_cat(c);
    if (*c->p != '|') return left;
    c->p++;
    RxChain right = rx_parse_alt(c);
    Rx *a = rx_node(c, RX_ALT);
    Rx *j1 = rx_node(c, RX_JOIN); j1->owner = a;
    Rx *j2 = rx_node(c, RX_JOIN); j2->owner = a;
    if (left.t) left.t->next = j1;
    if (right.t) right.t->next = j2;
    a->child = left.h ? left.h : j1;
    a->alt = right.h ? right.h : j2;
    RxChain ch = {a, a};
    return ch;
}

/* ── matcher ── */

static const char *rx_str_begin;
static const char *rx_match_end;
static const char *rx_cap_s[RX_MAX_GROUPS], *rx_cap_e[RX_MAX_GROUPS];
static long rx_steps;          /* backtracking budget per match attempt */
#define RX_MAX_STEPS 2000000L
static void rx_step(void) {
    if (++rx_steps > RX_MAX_STEPS) clove_error("regex: too much backtracking");
}

/* Length of the line terminator at s (\n, \r\n, \r, U+0085, U+2028/9), or 0. */
static int rx_term_len(const char *s) {
    unsigned char a = (unsigned char)s[0];
    if (a == '\n') return 1;
    if (a == '\r') return s[1] == '\n' ? 2 : 1;
    if (a == 0xC2 && (unsigned char)s[1] == 0x85) return 2;
    if (a == 0xE2 && (unsigned char)s[1] == 0x80 && ((unsigned char)s[2] == 0xA8 || (unsigned char)s[2] == 0xA9)) return 3;
    return 0;
}

/* One character against a CHAR/ANY/CLASS node; advances *pp on a match. */
static bool rx_one(const Rx *r, const char **pp) {
    const char *s = *pp;
    if (!*s) return false;
    switch (r->type) {
        case RX_CHAR:
            if (r->cp < 0x80) {
                bool hit = (r->flags & RXF_ICASE) ? tolower((unsigned char)*s) == tolower(r->cp)
                                                  : *s == (char)r->cp;
                if (hit) *pp = s + 1;
                return hit;
            }
            { const char *p = s; if (utf8_next(&p) != r->cp) return false; *pp = p; return true; }
        case RX_ANY:
            if (!(r->flags & RXF_DOTALL) && rx_term_len(s)) return false;
            utf8_next(pp);                 /* one CODEPOINT, not one byte */
            return true;
        default: {
            const char *p = s;
            if (!rx_class_test(r, utf8_next(&p), r->flags)) return false;
            *pp = p;
            return true;
        }
    }
}

/* Start of the codepoint before p (never before floor), matching how
 * utf8_next steps forward over valid and invalid bytes alike. */
static const char *rx_back1(const char *p, const char *floor) {
    for (int k = 2; k <= 4 && p - k >= floor; k++) {
        const char *q = p - k;
        if (((unsigned char)*q & 0xC0) == 0x80) continue;
        const char *t = q;
        utf8_next(&t);
        if (t == p) return q;
        break;
    }
    return p - 1;
}

static bool rx_m(Rx *r, const char *s) {
    clove_check_stack();      /* deep nested groups or a long complex star: an error, not a crash */
    if (!r) { rx_match_end = s; return true; }
    switch (r->type) {
        case RX_CHAR: case RX_ANY: case RX_CLASS: {
            const char *p = s;
            return rx_one(r, &p) && rx_m(r->next, p);
        }
        case RX_REP: {
            const char *p = s;
            int n = 0;
            for (; n < r->min; n++) if (!rx_one(r->child, &p)) return false;
            if (r->lazy) {
                for (;;) {
                    rx_step();
                    if (rx_m(r->next, p)) return true;
                    if ((r->max >= 0 && n >= r->max) || !rx_one(r->child, &p)) return false;
                    n++;
                }
            }
            const char *floor = p;
            while ((r->max < 0 || n < r->max) && rx_one(r->child, &p)) n++;
            if (r->possessive) return rx_m(r->next, p);
            for (;;) {
                rx_step();
                if (rx_m(r->next, p)) return true;
                if (p == floor) return false;
                p = rx_back1(p, floor);
            }
        }
        case RX_BOL:
            if (r->cp == 1 || !(r->flags & RXF_MULTI)) { if (s != rx_str_begin) return false; }
            else if (s != rx_str_begin && !(*s && (s[-1] == '\n' || (s[-1] == '\r' && *s != '\n'))))
                return false;
            return rx_m(r->next, s);
        case RX_EOL: {   /* cp: 0 '$', 1 \Z (end or before a final line end), 2 \z */
            int t = 0;
            bool at = *s == '\0' ||
                (r->cp != 2 && (t = rx_term_len(s)) > 0 &&
                 ((r->cp == 0 && (r->flags & RXF_MULTI)) || s[t] == '\0') &&
                 !(*s == '\n' && s > rx_str_begin && s[-1] == '\r'));
            return at && rx_m(r->next, s);
        }
        case RX_WB: {  /* \b boundary / \B non-boundary (\w = [A-Za-z0-9_]) */
            int wprev = (s != rx_str_begin) && (isalnum((unsigned char)s[-1]) || s[-1] == '_');
            int wcur  = (*s != '\0') && (isalnum((unsigned char)*s) || *s == '_');
            return ((wprev != wcur) != r->neg) && rx_m(r->next, s);
        }
        case RX_GS: {
            const char *save = rx_cap_s[r->group];
            rx_cap_s[r->group] = s;
            if (rx_m(r->next, s)) return true;
            rx_cap_s[r->group] = save;
            return false;
        }
        case RX_GE: {
            const char *save = rx_cap_e[r->group];
            rx_cap_e[r->group] = s;
            if (rx_m(r->next, s)) return true;
            rx_cap_e[r->group] = save;
            return false;
        }
        case RX_BACKREF: {
            /* match the exact text captured by group N (empty if it never matched) */
            const char *cs = rx_cap_s[r->group], *ce = rx_cap_e[r->group];
            if (!cs || !ce || ce < cs) return false;   /* group did not take part: fail, as Java */
            size_t len = (size_t)(ce - cs);
            if (r->flags & RXF_ICASE) {
                for (size_t i = 0; i < len; i++)
                    if (!s[i] || tolower((unsigned char)s[i]) != tolower((unsigned char)cs[i])) return false;
            } else if (strncmp(s, cs, len) != 0) return false;
            return rx_m(r->next, s + len);
        }
        case RX_LA: {
            /* zero-width lookahead: sub-match here, consume nothing */
            const char *save_end = rx_match_end;
            bool m = rx_m(r->child, s);
            rx_match_end = save_end;
            if (m == r->neg) return false;
            return rx_m(r->next, s);
        }
        case RX_LB: {
            /* zero-width lookbehind: the child must match from some earlier
             * start and end exactly here. Nearest start first, like Java. */
            const char *p = s, *save = r->last;
            bool m = false;
            r->last = s;
            for (int n = 0; ; n++) {
                rx_step();
                if (n >= r->min && (m = rx_m(r->child, p))) break;
                if (p == rx_str_begin || (r->max >= 0 && n >= r->max)) break;
                p = rx_back1(p, rx_str_begin);
            }
            r->last = save;
            return m != r->neg && rx_m(r->next, s);
        }
        case RX_LBEND: return s == r->owner->last;
        case RX_ATOMIC: {
            /* the child's first match is final: no backtracking into it */
            const char *save_end = rx_match_end;
            bool m = rx_m(r->child, s);
            const char *end = rx_match_end;
            rx_match_end = save_end;
            return m && rx_m(r->next, end);
        }
        case RX_ALT:  rx_step(); return rx_m(r->child, s) || rx_m(r->alt, s);
        case RX_JOIN: return rx_m(r->owner->next, s);
        case RX_LOOP: return rx_m(r->owner, s);
        case RX_STAR: {
            rx_step();
            if (r->lazy && rx_m(r->next, s)) return true;
            if (s != r->last) {           /* empty-iteration cycle guard */
                const char *save = r->last;
                r->last = s;
                if (rx_m(r->child, s)) { r->last = save; return true; }
                r->last = save;
            }
            if (!r->lazy) return rx_m(r->next, s);
            return false;
        }
    }
    return false;
}

/* Rewrite before parsing: \Q...\E becomes escaped literals, and when an
 * (?x) flag appears anywhere, unescaped whitespace and #-comments go.
 * Classes and escaped pairs are copied raw. Returns a malloc'd pattern. */
static char *rx_preprocess(const char *p) {
    static const char lb[] = "(?>\\r\\n|[\\n\\x0B\\f\\r\\x{85}\\x{2028}\\x{2029}])";
    bool extended = false, in_class = false;
    size_t nR = 0;
    for (size_t i = 0; p[i]; i++) {
        if (p[i] == '\\' && p[i + 1]) { nR += p[i + 1] == 'R'; i++; continue; }
        if (p[i] == '(' && p[i + 1] == '?') {
            size_t j = i + 2;
            while (p[j] && strchr("imsxuUd-", p[j])) { if (p[j] == 'x') extended = true; j++; }
        }
    }
    char *out = xmalloc(2 * strlen(p) + nR * sizeof lb + 1);
    size_t o = 0;
    for (size_t i = 0; p[i]; ) {
        char ch = p[i];
        if (ch == '\\' && p[i + 1] == 'Q') {
            for (i += 2; p[i] && !(p[i] == '\\' && p[i + 1] == 'E'); i++) {
                if ((unsigned char)p[i] < 0x80 && !isalnum((unsigned char)p[i])) out[o++] = '\\';
                out[o++] = p[i];
            }
            if (p[i]) i += 2;
            continue;
        }
        if (ch == '\\' && p[i + 1] == 'R' && !in_class) {   /* \R: any line break */
            memcpy(out + o, lb, sizeof lb - 1); o += sizeof lb - 1; i += 2;
            continue;
        }
        if (ch == '\\' && p[i + 1]) { out[o++] = p[i++]; out[o++] = p[i++]; continue; }
        if (in_class) { if (ch == ']') in_class = false; out[o++] = p[i++]; continue; }
        if (ch == '[') {
            in_class = true; out[o++] = p[i++];
            if (p[i] == '^') out[o++] = p[i++];
            if (p[i] == ']') out[o++] = p[i++];     /* []a] : a literal ] */
            continue;
        }
        if (extended) {
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f') { i++; continue; }
            if (ch == '#') { while (p[i] && p[i] != '\n') i++; continue; }
        }
        out[o++] = p[i++];
    }
    out[o] = '\0';
    return out;
}

/* Compile into a malloc'd pool; caller frees pool. `full` chains an
 * absolute end anchor INSIDE the program, so a failed full match
 * backtracks into alternations/quantifiers: (step|steps) must retry the
 * longer branch when "step" leaves input unconsumed. (Wrapping textually as
 * (...)$ would shift group numbers.) */
static Rx *rx_compile_mode(const char *pattern, Rx **pool_out, int *ngroups_out, bool full) {
    RxC c;
    char *clean = rx_preprocess(pattern);
    c.p = clean;
    c.pool = xmalloc(sizeof(Rx) * RX_MAX_NODES);
    c.npool = 0;
    c.ngroups = 1;  /* group 0 = whole match */
    c.flags = 0;
    RxChain top = rx_parse_alt(&c);
    if (*c.p) { free(c.pool); free(clean); clove_error("regex: unmatched )"); }
    free(clean);  /* nodes copied what they need; chars no longer referenced */
    if (full) {
        Rx *eol = rx_node(&c, RX_EOL);
        eol->cp = 2;
        if (top.t) top.t->next = eol;
        if (!top.h) top.h = eol;
    }
    *pool_out = c.pool;
    *ngroups_out = c.ngroups;
    return top.h;  /* may be NULL: empty pattern matches everywhere */
}
static Rx *rx_compile(const char *pattern, Rx **pool_out, int *ngroups_out) {
    return rx_compile_mode(pattern, pool_out, ngroups_out, false);
}
static Rx *rx_compile_full(const char *pattern, Rx **pool_out, int *ngroups_out) {
    return rx_compile_mode(pattern, pool_out, ngroups_out, true);
}

/* Build the Clojure-style result: string when no groups, else
 * [full g1 g2 ...] with nil for unmatched groups. */
static Clove *rx_result(const char *mstart, int ngroups) {
    Clove *full = mk_str(mstart, (size_t)(rx_match_end - mstart));
    if (ngroups == 1) return full;
    Clove *v = mk_empty_vec();
    v = vec_conj1(v, full);
    for (int i = 1; i < ngroups; i++) {
        if (rx_cap_s[i] && rx_cap_e[i] && rx_cap_e[i] >= rx_cap_s[i])
            v = vec_conj1(v, mk_str(rx_cap_s[i], (size_t)(rx_cap_e[i] - rx_cap_s[i])));
        else
            v = vec_conj1(v, NIL);
    }
    return v;
}

static void rx_reset_caps(void) {
    memset(rx_cap_s, 0, sizeof rx_cap_s);
    memset(rx_cap_e, 0, sizeof rx_cap_e);
    rx_steps = 0;
}

static Clove *prim_re_find(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *pat = as_str(argv[0], "re-find");
    char *s = as_str(argv[1], "re-find");
    Rx *pool; int ngroups;
    Rx *prog = rx_compile(pat, &pool, &ngroups);
    rx_str_begin = s;
    for (const char *start = s; ; ) {
        rx_reset_caps();
        if (rx_m(prog, start)) {
            Clove *r = rx_result(start, ngroups);
            free(pool);
            return r;
        }
        if (!*start) break;
        utf8_next(&start);         /* next CODEPOINT: never try mid-char */
    }
    free(pool);
    return NIL;
}

static Clove *prim_re_matches(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *pat = as_str(argv[0], "re-matches");
    char *s = as_str(argv[1], "re-matches");
    Rx *pool; int ngroups;
    /* anchored compile: full-match failure backtracks into alternations */
    Rx *prog = rx_compile_full(pat, &pool, &ngroups);
    rx_str_begin = s;
    rx_reset_caps();
    Clove *r = NIL;
    if (rx_m(prog, s))
        r = rx_result(s, ngroups);
    free(pool);
    return r;
}

/* Front-anchored match (Java Matcher.lookingAt): match at position 0 only, NOT
 * required to reach the end. Returns the matched prefix (string, or [whole g1..]
 * when there are groups) or nil. Backs instaparse's re-match-at-front. */
static Clove *prim_re_match_front(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    char *pat = as_str(argv[0], "clove/re-match-front");
    char *s = as_str(argv[1], "clove/re-match-front");
    Rx *pool; int ngroups;
    Rx *prog = rx_compile(pat, &pool, &ngroups);
    rx_str_begin = s;
    rx_reset_caps();
    Clove *r = NIL;
    if (rx_m(prog, s)) r = rx_result(s, ngroups);
    free(pool);
    return r;
}

static Clove *prim_re_seq(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *pat = as_str(argv[0], "re-seq");
    char *s = as_str(argv[1], "re-seq");
    Rx *pool; int ngroups;
    Rx *prog = rx_compile(pat, &pool, &ngroups);
    rx_str_begin = s;
    Clove *out = NIL, **t = &out;
    const char *pos = s;
    for (;;) {
        /* Find the next match at or after pos. */
        const char *start = pos;
        bool found = false;
        for (;; ) {
            rx_reset_caps();
            if (rx_m(prog, start)) { found = true; break; }
            if (!*start) break;
            utf8_next(&start);        /* next CODEPOINT */
        }
        if (!found) break;
        *t = mk_cons(rx_result(start, ngroups), NIL);
        t = &(*t)->as.cons.tail;
        if (rx_match_end > start) {
            pos = rx_match_end;       /* continue after the match */
        } else {
            if (!*start) break;       /* empty match at end: done */
            pos = start;              /* empty match: advance one codepoint */
            utf8_next(&pos);
        }
    }
    free(pool);
    return out;
}

static Clove *prim_set(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *t = thash_new(true);
    for (Clove *l = to_seq(argv[0]); l && l->tag == CLOVE_LIST; l = l->as.cons.tail)
        thash_assoc(t, l->as.cons.head, l->as.cons.head);
    return thash_persist(t);
}

static Clove *prim_hash_set(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *s = mk_set();
    for (int ai_ = 0; ai_ < nargs; ai_++)
        s = set_conj(s, argv[ai_]);
    return s;
}

static Clove *prim_disj(CloveEnv *env, Clove **argv, int nargs) {
    Clove *s = argv[0];
    if (s == NIL) return NIL;
    if (s->tag == CLOVE_SORTED && !s->as.sorted.is_map) {
        for (int i = 1; i < nargs; i++) s = sorted_remove(env, s, argv[i]);
        return s;
    }
    if (s->tag != CLOVE_SET) clove_error("disj: not a set");
    for (int i = 1; i < nargs; i++)
        s = set_disj(s, argv[i]);
    return s;
}


static Clove *prim_alias(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *a = as_str(argv[0], "alias*");
    const char *ns = as_str(argv[1], "alias*");
    const char *in = intern(a, strlen(a));
    const char *nsin = intern(ns, strlen(ns));
    const char *owner = cur_reader_ns;   /* the ns this alias belongs to */
    for (int i = 0; i < n_aliases; i++)
        if (alias_table[i] == in && alias_owner[i] == owner) { alias_ns[i] = nsin; return NIL; }
    if (n_aliases >= MAX_ALIASES) clove_error("too many aliases");
    alias_table[n_aliases] = in;
    alias_ns[n_aliases] = nsin;
    alias_owner[n_aliases] = owner;
    n_aliases++;
    return NIL;
}

/* (clove/refer* "from-ns/name" "source-ns/name") — register a refer alias. */
static Clove *prim_refer(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *f = as_str(argv[0], "refer*");
    const char *t = as_str(argv[1], "refer*");
    const char *fi = intern(f, strlen(f));
    const char *ti = intern(t, strlen(t));
    for (int i = 0; i < n_refers; i++)
        if (refer_from[i] == fi) { refer_to[i] = ti; return NIL; }
    if (n_refers >= MAX_REFERS) clove_error("too many refers");
    refer_from[n_refers] = fi; refer_to[n_refers] = ti; n_refers++;
    return NIL;
}

/* (clove/current-ns*) — the namespace being loaded ("user" at the top level). */
static Clove *prim_current_ns(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    return cur_reader_ns ? mk_str(cur_reader_ns, strlen(cur_reader_ns))
                         : mk_str("", 0);
}

/* (clove/in-ns* name-or-nil) — set the reader/def namespace, return the old.
 * nil means "back to the top level", which is the `user` namespace (so a later
 * top-level (:refer [reduce ..]) aliases under user/ instead of clobbering core). */
static Clove *prim_in_ns(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    const char *old = cur_reader_ns;
    Clove *v = argv[0];
    set_cur_ns(env_root(env), (v == NIL) ? intern("user", 4)
                                         : intern(v->as.str, strlen(v->as.str)));
    return old ? mk_str(old, strlen(old)) : NIL;
}

/* (clove/ns-publics* "ns") — vector of the bare names (strings) of every root
 * binding defined under the "ns/" prefix, skipping ^:private defs. Backs
 * `use` and :refer :all, so privates no longer leak through either.
 * (clove/ns-interns* "ns") — the same INCLUDING privates (Clojure ns-interns). */
static Clove *ns_names_vec(CloveEnv *env, const char *ns, bool include_private) {
    size_t nlen = strlen(ns);
    Clove *out = mk_empty_vec();
    for (Binding *b = env_root(env)->bindings; b; b = b->next) {
        const char *nm = b->name;
        /* match "ns/<bare>" but not a deeper "ns/sub/..." qualified name */
        if (strncmp(nm, ns, nlen) == 0 && nm[nlen] == '/') {
            const char *bare = nm + nlen + 1;
            if (*bare && !strchr(bare, '/') &&
                (include_private || !is_private_def(nm)))
                out = vec_conj1(out, mk_str(bare, strlen(bare)));
        }
    }
    return out;
}
static Clove *prim_ns_publics(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    return ns_names_vec(env, as_str(argv[0], "ns-publics*"), false);
}
static Clove *prim_ns_interns(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    return ns_names_vec(env, as_str(argv[0], "ns-interns*"), true);
}

/* (clove/namespaces*) — vector of every registered namespace name (strings).
 * Backs all-ns/find-ns/the-ns. */
static Clove *prim_namespaces(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    Clove *out = mk_empty_vec();
    for (int i = 0; i < n_namespaces; i++)
        out = vec_conj1(out, mk_str(ns_registry[i], strlen(ns_registry[i])));
    return out;
}

/* (clove/create-ns* "ns") — register without entering (backs create-ns). */
static Clove *prim_create_ns(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *s = as_str(argv[0], "create-ns*");
    register_ns(intern(s, strlen(s)));
    return NIL;
}

/* (clove/ns-aliases* "ns") — map of alias string -> target-ns string for the
 * aliases registered by that namespace ("user" also sees REPL/global ones). */
static Clove *prim_ns_aliases(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *ns = as_str(argv[0], "ns-aliases*");
    const char *owner = intern(ns, strlen(ns));
    bool user = !strcmp(ns, "user");
    Clove *m = mk_map();
    for (int i = 0; i < n_aliases; i++)
        if (alias_owner[i] == owner || (user && alias_owner[i] == NULL))
            m = map_assoc(m, mk_str(alias_table[i], strlen(alias_table[i])),
                          mk_str(alias_ns[i], strlen(alias_ns[i])));
    return m;
}

/* (clove/resolve-maybe "name") — the value bound to that (string) name, or nil
 * if unbound. Used by `clove -m` to find a namespace's -main without throwing. */
static Clove *prim_resolve_maybe(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    /* A symbol arg keeps its home_ns so per-ns aliases / home-ns-qualified defs
     * resolve (a stringified name loses it); a string arg resolves globally. */
    Clove *arg = argv[0];
    if (arg == NIL) return NIL;
    const char *raw, *home_ns = NULL;
    if (arg->tag == CLOVE_SYMBOL) { raw = arg->as.symc.name; home_ns = arg->as.symc.home_ns; }
    else raw = as_str(arg, "resolve-maybe");
    const char *name = intern(raw, strlen(raw));
    /* root_find handles the (require :as) alias + clojure.core fallbacks, so
     * a qualified name like edn/read-char* resolves to its real binding. */
    Binding *b = root_find(env_root(env), name, home_ns, false);
    return b ? b->value : NIL;
}

/* ── documentation natives (the `doc` / `apropos` substrate) ── */

/* (clove/doc-put* "name" "text") — register a docstring under a root-binding
 * name. The docs.clj battery bulk-loads native/prelude docs through this. */
static Clove *prim_doc_put(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *name = as_str(argv[0], "clove/doc-put*");
    char *text = as_str(argv[1], "clove/doc-put*");
    const char *args = (nargs > 2 && argv[2] != NIL) ? as_str(argv[2], "clove/doc-put*") : NULL;
    doc_put(intern(name, strlen(name)), text, args);
    return NIL;
}

/* (clove/fn-source* f) — the fn's arity clauses as FORMS: (([params] body...)
 * ...) — the stored source, so `source` can reconstruct a defn. nil for
 * natives/non-fns (no source retained). */
/* Trace snapshot of the most recent throw (caught or not): the
 * "  at (f ...) line N" block as a string, nil if it had no located frames.
 * Lets user code inspect where a caught exception came from; the top-level
 * error printer renders the same data. */
static Clove *prim_last_trace(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    if (!err_trace[0]) return NIL;
    return mk_str(err_trace, strlen(err_trace));
}

/* (clove/pprint-str* x width) — pretty-printed rendering, no trailing \n. */
static Clove *prim_pprint_str(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int width = (nargs > 1 && argv[1] != NIL && argv[1]->tag == CLOVE_INT)
        ? (int)argv[1]->as.i : 80;
    if (width < 20) width = 20;
    SBuf sb = {0};
    pp_to(&sb, argv[0], 0, width, 0);
    Clove *r = mk_str(sb.data ? sb.data : "", sb.len);
    free(sb.data);
    return r;
}

/* (clove/nan?* x) — the one predicate Clojure-level code can't express here:
 * = short-circuits on cell identity, and num_cmp treats NaN as equal-to-all. */
static Clove *prim_nan_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    return mk_bool(v != NIL && v->tag == CLOVE_DOUBLE && v->as.d != v->as.d);
}

static Clove *prim_fn_source(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *f = argv[0];
    if (f == NIL || f->tag != CLOVE_FN) return NIL;
    return f->as.fn.arities;
}

/* (clove/doc-info* sym) — {:name "stored" :doc text|nil :arglists (…)|nil
 * :macro? bool :native? bool}, or nil when the symbol neither resolves nor
 * has a doc entry. Resolution mirrors symbol lookup (root_find), so the
 * answer matches what evaluating the symbol would find. */
static Clove *prim_doc_info(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    Clove *arg = argv[0];
    if (arg == NIL) return NIL;
    const char *raw, *home_ns = NULL;
    if (arg->tag == CLOVE_SYMBOL) { raw = arg->as.symc.name; home_ns = arg->as.symc.home_ns; }
    else raw = as_str(arg, "clove/doc-info*");
    const char *name = intern(raw, strlen(raw));
    Binding *b = root_find(env_root(env), name, home_ns, false);
    const char *doc = doc_get(b ? b->name : name);
    if (!b && !doc) return NIL;
    Clove *v = b ? b->value : NIL;
    Clove *arglists = NIL;   /* consed back-to-front → prints in source order */
    if (v != NIL && v->tag == CLOVE_FN) {
        Clove *ars[32];      /* C locals/stack arrays are conservatively scanned */
        size_t na = 0;
        for (Clove *ar = v->as.fn.arities; ar != NIL && ar->tag == CLOVE_LIST && na < 32;
             ar = ar->as.cons.tail)
            ars[na++] = ar->as.cons.head;
        for (size_t k = na; k > 0; k--) {
            Clove *params = ars[k - 1]->as.cons.head;
            size_t n = 0;
            for (Clove *p = params; p != NIL && p->tag == CLOVE_LIST; p = p->as.cons.tail) n++;
            /* items cells stay reachable via the fn itself during allocation */
            Clove **items = xmalloc(sizeof(Clove *) * (n ? n : 1));
            size_t i = 0;
            for (Clove *p = params; p != NIL && p->tag == CLOVE_LIST; p = p->as.cons.tail)
                items[i++] = p->as.cons.head;
            Clove *pv = mk_vector(items, n);
            free(items);
            arglists = mk_cons(pv, arglists);
        }
    }
    const char *stored = b ? b->name : name;
    if (arglists == NIL) {   /* natives: parse the registry's printed form */
        const char *args = doc_args_get(stored);
        if (args) {
            int save_line = rd_line; const char *save_start = rd_line_start;
            Clove *save_file = rd_file_cell;
            rd_line = 0; rd_file_cell = NULL;
            const char *p = args;
            Clove *form = read_form(&p);
            rd_line = save_line; rd_line_start = save_start; rd_file_cell = save_file;
            if (form && form != NIL && form->tag == CLOVE_LIST) arglists = form;
        }
    }
    Clove *m = mk_map();
    m = map_assoc(m, mk_kw(intern("name", 4)), mk_str(stored, strlen(stored)));
    m = map_assoc(m, mk_kw(intern("doc", 3)),
                  doc ? mk_str(doc, strlen(doc)) : NIL);
    m = map_assoc(m, mk_kw(intern("macro?", 6)),
                  mk_bool(macro_fn_of(env, v) != NULL));
    m = map_assoc(m, mk_kw(intern("native?", 7)),
                  mk_bool(v != NIL && v->tag == CLOVE_NATIVE));
    m = map_assoc(m, mk_kw(intern("arglists", 8)), arglists);
    return m;
}

/* (clove/root-names*) — every root binding's name as a vector of strings
 * (apropos / discovery from clove code). */
static Clove *prim_root_names(CloveEnv *env, Clove **argv, int nargs) {
    (void)argv; (void)nargs;
    CloveEnv *root = env_root(env);
    size_t n = 0;
    for (Binding *b = root->bindings; b; b = b->next) n++;
    Clove **items = xmalloc(sizeof(Clove *) * (n ? n : 1));
    size_t i = 0;
    /* the heap items array is NOT GC-scanned: root each built string on the
     * value stack until the vector owns them */
    size_t base = vsp;
    for (Binding *b = root->bindings; b && i < n; b = b->next) {
        Clove *s = mk_str(b->name, strlen(b->name));
        items[i++] = s;
        vpush(s);
    }
    Clove *v = mk_vector(items, i);
    free(items);
    vsp = base;
    return v;
}

/* (clove/resolve-var name) -> a Var (named reference to the binding) or nil. The
 * Var derefs to the binding's CURRENT value (so it tracks redefs) and carries
 * {:name :ns} metadata — this is what the public resolve / (var x) / #'x give,
 * so reflective code like potemkin's import-def can read a def's name. */
static Clove *mk_var_cell(Binding *b) {
    Clove *v = alloc(CLOVE_VAR);
    v->as.var.name = b->name;
    const char *slash = strrchr(b->name, '/');
    const char *bare = slash ? slash + 1 : b->name;
    Clove *m = map_assoc(mk_map(), mk_kw(intern("name", 4)), mk_sym(intern(bare, strlen(bare))));
    if (slash)
        m = map_assoc(m, mk_kw(intern("ns", 2)), mk_sym(intern(b->name, (size_t)(slash - b->name))));
    v->meta = m;
    return v;
}

/* {var val ...} -> root Bindings + values; returns the count */
static int dyn_map_slots(CloveEnv *env, Clove *m, Binding **slots, Clove **vals,
                         int cap, const char *who) {
    if (m == NIL) return 0;
    if (m->tag != CLOVE_MAP) clove_error("%s: expected a map of vars, got %s", who, val_desc(m));
    int n = 0;
    for (Clove *e = map_entry_list(m); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
        Clove *k = e->as.cons.head->as.cons.head;
        if (k == NIL || k->tag != CLOVE_VAR) clove_error("%s: %s is not a var", who, val_desc(k));
        Binding *b = root_find(env_root(env), k->as.var.name, NULL, false);
        if (!b) clove_error("%s: unbound var %s", who, k->as.var.name);
        if (n == cap) clove_error("%s: too many vars", who);
        slots[n] = b;
        vals[n++] = e->as.cons.head->as.cons.tail;
    }
    return n;
}

/* (with-bindings* {var val} f & args) */
static Clove *prim_with_bindings(CloveEnv *env, Clove **argv, int nargs) {
    if (nargs < 2) clove_error("with-bindings*: needs a map and a fn");
    Binding *slots[64];
    Clove *vals[64];
    int n = dyn_map_slots(env, argv[0], slots, vals, 64, "with-bindings*");
    DynFrame fr = { NULL, n, slots, vals, NULL };
    return dyn_run(env, &fr, NULL, argv[1], argv + 2, nargs - 2);
}

/* (get-thread-bindings) -> {var val} for every var bound in this fiber or
 * its resumers. The fiber self var is left out: it names the running coroutine
 * and must not be conveyed (bound-fn*, future). */
static Clove *prim_get_thread_bindings(CloveEnv *env, Clove **argv, int nargs) {
    (void)argv; (void)nargs;
    const char *self_nm = intern("fiber/*self*", 12);
    Clove *m = mk_map();
    for (DynFrame *f = dyn_top; f; f = f->prev)
        for (int i = 0; i < f->n; i++) {
            Binding *b = f->slots[i];
            if (b->name == self_nm) continue;
            bool seen = false;
            for (DynFrame *g = dyn_top; g != f && !seen; g = g->prev)
                for (int j = 0; j < g->n; j++) if (g->slots[j] == b) { seen = true; break; }
            for (int j = 0; j < i && !seen; j++) if (f->slots[j] == b) seen = true;
            if (seen) continue;
            m = map_assoc(m, mk_var_cell(b), b->value);
        }
    (void)env;
    return m;
}

/* (push-thread-bindings {var val}) — an unscoped frame; pair with pop. */
static Clove *prim_push_thread_bindings(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    int cap = 255;
    Binding **slots = xmalloc(sizeof(Binding *) * cap);
    Clove *tmpv[255];
    int n = dyn_map_slots(env, argv[0], slots, tmpv, cap, "push-thread-bindings");
    Clove *box = alloc(CLOVE_RECUR);       /* GC-traced holder for saved[] */
    Clove **vals = box->as.recur.iv;
    if (n > 3) {
        vals = xmalloc(sizeof(Clove *) * (size_t)n);
        box->as.recur.iv[0] = (Clove *)vals;
        box->as.recur.spill = true;
    }
    for (int i = 0; i < n; i++) vals[i] = tmpv[i];
    box->as.recur.n = (uint8_t)n;
    dyn_boxes_b->value = mk_cons(box, dyn_boxes_b->value);
    DynFrame *fr = xmalloc(sizeof *fr);
    fr->prev = dyn_top; fr->n = n; fr->slots = slots; fr->saved = vals; fr->box = box;
    dyn_swap(fr);
    dyn_top = fr;
    return NIL;
}

static Clove *prim_pop_thread_bindings(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    if (!dyn_top || !dyn_top->box) clove_error("pop-thread-bindings without a matching push");
    dyn_pop();
    return NIL;
}

static Clove *prim_resolve_var(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    /* A symbol arg keeps its home_ns so per-ns aliases resolve correctly (a
     * stringified name would lose it); a string arg resolves globally. */
    Clove *arg = argv[0];
    if (arg == NIL) return NIL;
    const char *raw, *home_ns = NULL;
    if (arg->tag == CLOVE_SYMBOL) { raw = arg->as.symc.name; home_ns = arg->as.symc.home_ns; }
    else raw = as_str(arg, "resolve");
    const char *name = intern(raw, strlen(raw));
    Binding *b = root_find(env_root(env), name, home_ns, false);
    if (!b) return NIL;
    return mk_var_cell(b);
}

/* (clove/fn-arities f) -> [[fixed variadic?] ..] per arity. Lets the reflective
 * arity machinery (emmy.function uses .getDeclaredMethods) work without the JVM. */
static Clove *prim_fn_arities(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *f = argv[0];
    if (f == NIL || f->tag != CLOVE_FN) return mk_empty_vec();
    Clove *out = mk_empty_vec();
    for (Clove *ar = f->as.fn.arities; ar && ar->tag == CLOVE_LIST; ar = ar->as.cons.tail) {
        Clove *params = ar->as.cons.head->as.cons.head;
        size_t fixed; bool variadic; arity_info(params, &fixed, &variadic);
        Clove *pair[2] = { mk_int((int64_t)fixed), mk_bool(variadic) };
        out = vec_conj1(out, mk_vector(pair, 2));
    }
    return out;
}

/* (clove/set-var! var value) — set a Var's binding to value (backs alter-var-root). */
static Clove *prim_set_var(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    Clove *var = argv[0];
    if (var == NIL || var->tag != CLOVE_VAR) clove_error("set-var!: not a var");
    Binding *b = root_find(env_root(env), var->as.var.name, NULL, false);
    if (b) b->value = argv[1];
    return argv[1];
}

/* (clove/eval-forms* src) or (clove/eval-forms* src name) — read and eval each
 * top-level form in turn (NOT read-all-then-eval), so a leading (ns ..) is
 * active when later forms are READ — their bare refs to ns-local defs then
 * resolve. cur_reader_ns is saved/restored so loading a file doesn't leak its
 * ns to the caller. `name` (load-file passes its path) becomes the forms'
 * :file meta, so error traces can say which file a frame lives in. */
/* Evaluate one top-level form in the root env: VM-compile it as a zero-arg
 * chunk when possible, else tree-walk (see the comments inside). A literal
 * (do ...) is taken apart and its subforms evaluated one at a time, as JVM
 * Clojure does — so `(do (defmacro m ..) (m ..))` (reader-conditional
 * `#?(:clj (do ...))` bodies, specter's macro aliases) sees the macro at
 * its use. Compiled as one chunk, the use site is compiled before the
 * defmacro has run: the head only deopts at runtime, but its args were
 * already compiled as evaluations. */
static Clove *eval_toplevel(CloveEnv *root, Clove *form) {
    if (form->tag == CLOVE_LIST && form->as.cons.head != NIL &&
        form->as.cons.head->tag == CLOVE_SYMBOL &&
        form->as.cons.head->as.sym == intern("do", 2)) {
        Clove *last = NIL;
        vpush(form);
        for (Clove *a = form->as.cons.tail; a && a->tag == CLOVE_LIST; a = a->as.cons.tail)
            last = eval_toplevel(root, a->as.cons.head);
        vsp--;
        return last;
    }
    Clove *last;
    vpush(form);
    /* (def name <compound-expr>) bails the compiler (def isn't an op);
     * compile just the EXPR and def the quoted result via the tree-walker
     * — (def ans (loop ...)) shapes carry the hot loops in script files. */
    Clove *compile_body = form;
    Clove *def_name = NULL;
    if (form->tag == CLOVE_LIST && form->as.cons.head->tag == CLOVE_SYMBOL &&
        form->as.cons.head->as.sym == intern("def", 3)) {
        Clove *t1 = form->as.cons.tail;
        if (t1 != NIL && t1->tag == CLOVE_LIST && t1->as.cons.head->tag == CLOVE_SYMBOL &&
            t1->as.cons.tail != NIL && t1->as.cons.tail->tag == CLOVE_LIST &&
            t1->as.cons.tail->as.cons.tail == NIL &&
            t1->as.cons.tail->as.cons.head != NIL &&
            t1->as.cons.tail->as.cons.head->tag == CLOVE_LIST) {
            def_name = t1->as.cons.head;
            compile_body = t1->as.cons.tail->as.cons.head;
        }
    }
    Clove *chunk = vm_compile(root, NIL, mk_cons(compile_body, NIL));
    if (!chunk && def_name) {           /* expr uncompilable: whole-form fallback */
        def_name = NULL;
    }
    last = chunk ? vm_run(root, chunk) : eval(root, form);
    /* the whole form is the chunk's tail position, so a call form
     * compiles to a TAILCALL sentinel meant for apply's trampoline —
     * dispatch it here (volatile keep: the sentinel owns the argv). */
    Clove *volatile sentinel_keep = NIL;
    int tcf = -1;   /* trace-frame slot for the top-level tail call */
    while (last && last->tag == CLOVE_RECUR && last->meta) {
        sentinel_keep = last;
        if (g_tc_form) {
            if (tcf < 0 && eval_sp < EVAL_STACK_MAX) tcf = eval_sp++;
            if (tcf >= 0) eval_stack[tcf] = g_tc_form;
            g_tc_form = NULL;
        }
        Clove **av = last->as.recur.spill
            ? (Clove **)last->as.recur.iv[0] : last->as.recur.iv;
        last = apply(root, last->meta, av, (int)last->as.recur.n);
        (void)sentinel_keep;
    }
    if (tcf >= 0) eval_sp = tcf;
    if (chunk && def_name) {            /* now perform the def itself */
        vpush(last);
        Clove *q = mk_cons(mk_sym(intern("quote", 5)), mk_cons(last, NIL));
        Clove *d = mk_cons(mk_sym(intern("def", 3)),
                          mk_cons(def_name, mk_cons(q, NIL)));
        vpush(d);
        last = eval(root, d);
        vsp -= 2;
    }
    vsp--;
    return last;
}

static Clove *prim_eval_forms(CloveEnv *env, Clove **argv, int nargs) {
    const char *src = as_str(argv[0], "eval-forms");
    const char *saved_ns = cur_reader_ns;
    /* Fresh line tracking for the nested source (same discipline as
     * read-string): without it, forms loaded mid-file inherit the host
     * reader's position and their :line meta lands offset in error traces. */
    int save_line = rd_line;
    const char *save_start = rd_line_start;
    Clove *save_file = rd_file_cell;
    rd_line = 1;
    rd_line_start = src;
    rd_suppress_tags = 0;
    rd_file_cell = (nargs > 1 && argv[1] != NIL && argv[1]->tag == CLOVE_STRING)
        ? argv[1] : NULL;
    /* Top-level forms evaluate in the ROOT env, not the caller's lexical
     * scope — load-file runs inside clove/require-one's `let`, whose locals
     * (paths, hit, rel, ...) would otherwise shadow same-named globals in
     * the loaded file (a file defining (defn paths ..) resolved its own
     * call sites to require-one's candidate-list lazy seq). */
    CloveEnv *root = env;
    while (root->parent) root = root->parent;
    Clove *last = NIL;
    while (*src) {
        skip_ws(&src);
        if (!*src) break;
        Clove *form = read_form(&src);
        if (!form) break;
        /* Top-level forms get VM-compiled as zero-arg chunks (hot loops in
         * (def x (loop ...)) shapes were tree-walked: 2017-AoC-d15's 45M
         * iterations spent 40% in eval_inner + 16% resolve_symbol). Fallback
         * to the tree-walker when the compiler bails. The form is rooted on
         * the vstack across compile+run (macro splice mutates it in place). */
        last = eval_toplevel(root, form);
    }
    set_cur_ns(env_root(env), saved_ns);   /* restore ns + *ns* (NULL pre-boot: ok) */
    rd_line = save_line;
    rd_line_start = save_start;
    rd_file_cell = save_file;
    return last;
}

/* (macroexpand-1 form) — if form is a call to a macro, return its one-step
 * expansion (args unevaluated); otherwise return form unchanged. */
static Clove *prim_macroexpand_1(CloveEnv *env, Clove **argv, int nargs) {
    (void)nargs;
    Clove *form = argv[0];
    if (form == NIL || form->tag != CLOVE_LIST) return form;
    Clove *head = form->as.cons.head;
    if (head == NIL || head->tag != CLOVE_SYMBOL) return form;
    /* resolve head like resolve_symbol (locals, then root with home-ns), but
     * non-throwing — so a namespaced macro (loaded under (ns ..)) is found. */
    Clove *fn = NULL;
    for (CloveEnv *e = env; e->parent; e = e->parent) {
        Clove **p = env_local_find(e, head->as.symc.name);
        if (p) { fn = *p; break; }
    }
    if (!fn) {
        Binding *b = head->as.symc.root_cache;
        if (!b) b = root_find(env_root(env), head->as.symc.name, head->as.symc.home_ns, false);
        if (b) fn = b->value;
    }
    fn = macro_fn_of(env, fn);
    if (!fn) return form;
    size_t base = vsp;
    for (Clove *a = form->as.cons.tail; a && a->tag == CLOVE_LIST; a = a->as.cons.tail)
        vpush(a->as.cons.head);
    Clove *expansion = macro_expand1(env, fn, &vstack[base], (int)(vsp - base), form);
    vsp = base;
    return expansion;
}

static Clove *prim_with_meta(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    Clove *m = argv[1];
    if (m != NIL && m->tag != CLOVE_MAP) clove_error("with-meta: meta must be a map");
    /* Lenient (Clojure throws on a non-IObj): metadata is advisory, and libraries
     * attach it to immutable scalars they treat as values (Emmy on a ratio
     * coefficient, notebook annotations on nil). Pass the value through. */
    switch (v == NIL ? CLOVE_NIL : v->tag) {
        case CLOVE_LIST: case CLOVE_VECTOR: case CLOVE_MAP: case CLOVE_SET: case CLOVE_EMPTY:
        case CLOVE_FN: case CLOVE_SYMBOL: case CLOVE_STRING: break;
        default: return v;
    }
    Clove *c = alloc(v->tag);
    c->as = v->as;
    if (v->tag == CLOVE_VECTOR) {        /* tails are exclusively owned */
        c->as.vec.tail = tail_alloc(v->as.vec.taillen);
        memcpy(c->as.vec.tail, v->as.vec.tail, sizeof(Clove *) * v->as.vec.taillen);
    }
    if (v->tag == CLOVE_STRING) {        /* string buffers are owned: copy */
        size_t n = v->as.strx.nbytes;
        c->as.str = xmalloc(n + 1);
        memcpy(c->as.str, v->as.str, n + 1);
        c->as.strx.nbytes = (uint32_t)n;
        c->as.strx.ncp = STR_NCP_UNKNOWN;
        c->as.strx.cur_cp = c->as.strx.cur_byte = 0;
        c->as.strx.clean = false;
    }
    c->meta = m == NIL ? NULL : m;
    return c;
}

static Clove *prim_meta(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    /* a deftype instance implementing IMeta keeps its metadata in a :meta field
     * (the convention SCI's Var/Namespace follow) — return that, deref'd if it
     * is a mutable (atom) field. */
    if (v != NIL && v->tag == CLOVE_MAP) {
        Clove *ty, *mf;
        if (map_find(v, mk_kw(intern("clove/type", 10)), &ty) &&
            map_find(v, mk_kw(intern("meta", 4)), &mf)) {
            if (mf != NIL && mf->tag == CLOVE_ATOM) return mf->as.atom.value;
            return mf;
        }
    }
    /* Var metadata carries :name, :doc, :arglists (Clojure compat) — built on
     * demand from the doc registry + the binding's fn arities. Core docstrings
     * appear once docs.clj has loaded (any (doc ...)/(find-doc ...) call);
     * user defn docstrings are registered at definition time. */
    if (v != NIL && v->tag == CLOVE_VAR) {
        Clove *sym = mk_sym(v->as.var.name);
        Clove *args1[1] = { sym };
        if (!doc_get(v->as.var.name)) {          /* core docstrings: load docs.clj once */
            Binding *ed = root_find(env_root(env), intern("clove/ensure-docs!", 18), NULL, false);
            if (ed && ed->value != NIL) apply(env_root(env), ed->value, NULL, 0);
        }
        Clove *info = prim_doc_info(env, args1, 1);
        Clove *m = v->meta ? v->meta : mk_map();
        m = map_assoc(m, mk_kw(intern("name", 4)), sym);
        if (info != NIL && info->tag == CLOVE_MAP) {
            Clove *d, *al;
            if (map_find(info, mk_kw(intern("doc", 3)), &d) && d != NIL)
                m = map_assoc(m, mk_kw(intern("doc", 3)), d);
            if (map_find(info, mk_kw(intern("arglists", 8)), &al) && al != NIL)
                m = map_assoc(m, mk_kw(intern("arglists", 8)), al);
        }
        Clove *vm;
        if (g_var_meta && map_find(g_var_meta, sym, &vm) && vm != NIL && vm->tag == CLOVE_MAP)
            for (Clove *e = map_entry_list(vm); e && e->tag == CLOVE_LIST; e = e->as.cons.tail)
                m = map_assoc(m, e->as.cons.head->as.cons.head, e->as.cons.head->as.cons.tail);
        return m;
    }
    return (v != NIL && v->meta) ? v->meta : NIL;
}

/* (clove/var-meta! v m): replace var v's metadata (alter-meta!/reset-meta!) */
static Clove *prim_var_meta_set(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0], *m = argv[1];
    if (v == NIL || v->tag != CLOVE_VAR) clove_error("reset-meta!: expected a var");
    if (m != NIL && m->tag != CLOVE_MAP) clove_error("reset-meta!: metadata must be a map");
    var_meta_on_def(v->as.var.name, m == NIL ? mk_map() : m);
    return m;
}

static Clove *prim_identical(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    return mk_bool(argv[0] == argv[1] ||
                   (argv[0]->tag == CLOVE_INT && argv[1]->tag == CLOVE_INT &&
                    argv[0]->as.i == argv[1]->as.i));  /* small-int cache parity */
}

static Clove *prim_int(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_INT) return v;
    if (v != NIL && v->tag == CLOVE_CHAR) return mk_int((int64_t)v->as.chr);  /* (int \a) => 97 */
    if (v != NIL && v->tag == CLOVE_DOUBLE) {
        /* Clojure's RT.longCast: truncate; NaN is 0; outside the long range
         * throws (a bare C cast there is undefined behavior). 2^63 itself
         * passes Java's `x > Long.MAX_VALUE` test and saturates. */
        double d = v->as.d;
        if (d != d) return mk_int(0);
        if (d == 9223372036854775808.0) return mk_int(INT64_MAX);
        if (d < -9223372036854775808.0 || d > 9223372036854775808.0) {
            SBuf sb = {0}; format_double(&sb, d);
            static SBuf vr;
            vr.len = 0;
            sb_puts(&vr, sb.data ? sb.data : "");
            free(sb.data);
            clove_error_cls("IllegalArgumentException", "Value out of range for long: %s", vr.data);
        }
        return mk_int((int64_t)d);
    }
    if (v != NIL && v->tag == CLOVE_BIGINT) {
        int64_t i;
        if (int_value(v, &i)) return mk_int(i);           /* (long 5N) => 5 */
        char *ds = big_to_decimal(v);
        static SBuf vr;
        vr.len = 0;
        sb_puts(&vr, ds);
        free(ds);
        clove_error_cls("IllegalArgumentException", "Value out of range for long: %s", vr.data);
    }
    if (v != NIL && (v->tag == CLOVE_BIGDEC || v->tag == CLOVE_RATIO)) {   /* (long 2.7M) => 2 */
        Clove *q; big_divmod(rat_num(v), rat_den(v), &q, NULL);
        if (q->tag != CLOVE_INT) {   /* RT.longCast(Ratio): the truncated quotient's range check */
            char *ds = big_to_decimal(q);
            static SBuf vr;
            vr.len = 0;
            sb_puts(&vr, ds);
            free(ds);
            clove_error_cls("IllegalArgumentException", "Value out of range for long: %s", vr.data);
        }
        return q;
    }
    if (v != NIL && v->tag == CLOVE_STRING && v->as.str[0])
        return mk_int((int64_t)(unsigned char)v->as.str[0]);  /* lenient: (int "a") */
    clove_error("int: expected a number or character");
    return NIL;
}

static Clove *prim_getenv_raw(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *v = getenv(as_str(argv[0], "clove/env*"));
    return v ? mk_str(v, strlen(v)) : NIL;
}

static Clove *prim_sharedir(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    return mk_str(CLOVE_SHAREDIR, strlen(CLOVE_SHAREDIR));
}

/* The share dir relative to THIS executable (PREFIX/bin/clove -> PREFIX/share/clove),
 * so a binary installed under any PREFIX finds its batteries regardless of the
 * compile-time CLOVE_SHAREDIR. nil if the exe path can't be determined. */
/* Absolute path of the running executable; false when the platform can't say. */
static bool exe_path(char *buf, size_t bufsz) {
#if defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", buf, bufsz - 1);
    if (n <= 0) return false;
    buf[(size_t)n] = '\0';
    return true;
#elif defined(__APPLE__)
    char raw[4096];
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) return false;
    if (!realpath(raw, buf)) return false;  /* resolve symlinks, like /proc/self/exe */
    return true;
#elif defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)bufsz);
    if (n == 0 || n >= bufsz) return false;
    for (char *p = buf; *p; p++) if (*p == '\\') *p = '/';
    return true;
#else
    (void)buf; (void)bufsz;
    return false;
#endif
}

/* (clove/exe-dir*) — directory holding the executable. A repo build keeps its
 * batteries and vendor/ right next to the binary, so this goes on the load
 * path: an uninstalled ./clove then resolves requires from any cwd. */
static Clove *prim_exe_dir(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    char buf[4096];
    if (!exe_path(buf, sizeof buf)) return NIL;
    char *slash = strrchr(buf, '/');
    if (!slash || slash == buf) return NIL;
    *slash = '\0';
    return mk_str(buf, strlen(buf));
}

static Clove *prim_exe_sharedir(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    char buf[4096];
    if (!exe_path(buf, sizeof buf)) return NIL;
    char *slash = strrchr(buf, '/');     /* drop the exe name -> .../bin */
    if (!slash) return NIL;
    *slash = '\0';
    slash = strrchr(buf, '/');           /* drop "bin" -> PREFIX */
    if (!slash) return NIL;
    *slash = '\0';
    char path[sizeof(buf) + 32];
    snprintf(path, sizeof(path), "%s/share/clove", buf);
    return mk_str(path, strlen(path));
}

/* (clove/os*) → :linux | :macos | :windows | :unknown — lets scripts and the
 * test suite skip sections that need a POSIX shell, cc, or coroutines. */
static Clove *prim_os(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
#if defined(_WIN32)
    const char *n = "windows";
#elif defined(__APPLE__)
    const char *n = "macos";
#elif defined(__linux__)
    const char *n = "linux";
#else
    const char *n = "unknown";
#endif
    return mk_kw(intern(n, strlen(n)));
}

static Clove *prim_hash(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int((int64_t)clove_hash(argv[0]));
}

static Clove *prim_type(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v == NIL) return NIL;
    if (v->tag == CLOVE_MAP) {  /* records are maps tagged with :clove/type */
        Clove *t;
        if (map_find(v, mk_kw(intern("clove/type", 10)), &t)) return t;
        return mk_kw(intern("map", 3));
    }
    const char *n;
    switch (v->tag) {
        case CLOVE_BOOL: n = "boolean"; break;
        case CLOVE_INT: n = "int"; break;
        case CLOVE_BIGINT: n = "bigint"; break;
        case CLOVE_RATIO: n = "ratio"; break;
        case CLOVE_BIGDEC: n = "BigDecimal"; break;
        case CLOVE_VAR: n = "var"; break;
        case CLOVE_DOUBLE: n = "double"; break;
        case CLOVE_STRING: n = "string"; break;
        case CLOVE_CHAR: n = "char"; break;
        case CLOVE_KEYWORD: n = "keyword"; break;
        case CLOVE_SYMBOL: n = "symbol"; break;
        case CLOVE_LIST: case CLOVE_EMPTY: n = "list"; break;
        case CLOVE_LAZY: n = "lazy-seq"; break;
        case CLOVE_VECTOR: n = "vector"; break;
        case CLOVE_SET: n = "set"; break;
        case CLOVE_SORTED: n = v->as.sorted.is_map ? "sorted-map" : "sorted-set"; break;
        case CLOVE_IARRAY: n = v->as.iarr.dbl ? "double-array" : v->as.iarr.bytes ? "byte-array" : "int-array"; break;
        case CLOVE_TVEC: n = "transient-vector"; break;
        case CLOVE_THASH: n = v->as.map.is_set ? "transient-set" : "transient-map"; break;
        case CLOVE_ATOM: n = "atom"; break;
        case CLOVE_FN: case CLOVE_NATIVE: n = "fn"; break;
        case CLOVE_CORO: n = "coroutine"; break;
        default: n = "unknown"; break;
    }
    return mk_kw(intern(n, strlen(n)));
}

/* (clove/chunk-map* f s n) => [strict-result-list rest-seq]; consumes at
 * most n elements but NEVER FORCES an unrealized lazy tail after the
 * first element. Already-realized list runs chunk at full speed, but
 * (map f (iterate g x)) advances one element per step — over-realizing
 * past a take-while boundary called user fns on values they were never
 * meant to see (JVM map doesn't chunk unchunked sources either). */
static Clove *prim_chunk_map(CloveEnv *env, Clove **argv, int nargs) {
    Clove *f = argv[0];
    Clove *s = seq1(argv[1]);
    int64_t n = as_int(argv[2], "chunk-map");
    Clove *out = NIL, **t = &out;
    while (n-- > 0 && s != NIL) {
        *t = mk_cons(apply(env, f, &s->as.cons.head, 1), NIL);
        t = &(*t)->as.cons.tail;
        Clove *tail = s->as.cons.tail;
        if (tail != NIL && tail->tag == CLOVE_LAZY &&
            lazy_unrealized(tail)) { s = tail; break; }
        s = seq1(tail);
    }
    Clove *pair[2] = {out, s};
    return mk_vector(pair, 2);
}

static Clove *prim_chunk_filter(CloveEnv *env, Clove **argv, int nargs) {
    Clove *f = argv[0];
    Clove *s = seq1(argv[1]);
    int64_t n = as_int(argv[2], "chunk-filter");
    Clove *out = NIL, **t = &out;
    while (n-- > 0 && s != NIL) {
        if (is_truthy(apply(env, f, &s->as.cons.head, 1))) {
            *t = mk_cons(s->as.cons.head, NIL);
            t = &(*t)->as.cons.tail;
        }
        Clove *tail = s->as.cons.tail;
        if (tail != NIL && tail->tag == CLOVE_LAZY &&
            lazy_unrealized(tail)) { s = tail; break; }
        s = seq1(tail);
    }
    Clove *pair[2] = {out, s};
    return mk_vector(pair, 2);
}

/* (clove/onto strict-list tail) — splice `tail` (possibly lazy) onto the end of
 * `lst`. lst is a fresh, unshared chunk list from the chunk-map / chunk-filter
 * natives, so we mutate its last cons in place instead of copying every element
 * (this is the hot map/filter chunk-splice — copying doubled conses per item). */
static Clove *prim_onto(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *lst = argv[0];
    Clove *tail = argv[1];
    if (lst == NIL || lst->tag != CLOVE_LIST) return tail;
    Clove *l = lst;
    while (l->as.cons.tail != NIL && l->as.cons.tail->tag == CLOVE_LIST)
        l = l->as.cons.tail;
    l->as.cons.tail = tail;
    return lst;
}

static Clove *prim_gc(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    gc_explicit = true;
    gc_collect();
    gc_explicit = false;
    return mk_int((int64_t)gc_freed_last);  /* cells freed by this collection */
}

/* (clove/heap-bytes*) -> bytes held in cell blocks: what the collector
 * itself has mapped, independent of how the OS counts RSS */
static Clove *prim_heap_bytes(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    return mk_int((int64_t)(cell_nblocks * sizeof(CellBlock)));
}

/* ── Exceptions ── */

static Clove *prim_throw(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    clove_throw_value(argv[0]);
    return NIL;  /* unreachable */
}

static const char *kw_message(void) { return intern("message", 7); }
static const char *kw_data(void)    { return intern("data", 4); }

static Clove *prim_ex_info(CloveEnv *env, Clove **argv, int nargs) {
    /* (ex-info msg data) => {:message msg :data data} — exceptions are plain
     * maps here, so all map functions work on them. */
    (void)env;
    Clove *m = mk_map();
    m = map_assoc(m, mk_kw(kw_message()), argv[0]);
    m = map_assoc(m, mk_kw(kw_data()), argv[1]);
    if (nargs >= 3 && argv[2] != NIL)           /* (ex-info msg data cause) */
        m = map_assoc(m, mk_kw(intern("cause", 5)), argv[2]);
    return exc_with_class(m, "ExceptionInfo");
}

/* (clove/ex-isa?* class x) — is x an exception of (a subclass of) class?
 * Backs instance? for exception classes; false for untyped values. */
static Clove *prim_ex_isa(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 2, "clove/ex-isa?*");
    Clove *c = argv[0];
    const char *ec = exc_class_of(argv[1]);
    if (!ec || c == NIL || (c->tag != CLOVE_KEYWORD && c->tag != CLOVE_SYMBOL)) return FALSE;
    return mk_bool(exc_isa(ec, class_simple(c->tag == CLOVE_KEYWORD ? c->as.kw : c->as.sym)));
}

/* (clove/ex-class* x) — the class keyword recorded on an exception, else nil.
 * `class` consults it; `type` deliberately does not (an ex-info still types
 * as :map, so protocols and multimethods extended to maps keep applying). */
static Clove *prim_ex_class(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 1, "clove/ex-class*");
    const char *ec = exc_class_of(argv[0]);
    return ec ? mk_kw(intern(ec, strlen(ec))) : NIL;
}

/* (clove/ex-typed* class-keyword ex) — ex re-classed (constructor shims). */
static Clove *prim_ex_typed(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 2, "clove/ex-typed*");
    if (argv[0] == NIL || argv[0]->tag != CLOVE_KEYWORD) clove_error("clove/ex-typed*: expected a class keyword");
    return exc_with_class(argv[1], class_simple(argv[0]->as.kw));
}

static Clove *prim_ex_message(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *e = argv[0];
    if (e != NIL && e->tag == CLOVE_STRING)             /* interpreter errors are strings; */
        return mk_str(e->as.str, strlen(e->as.str));     /* the message, minus the class meta */
    if (e != NIL && e->tag == CLOVE_MAP) {
        Clove *out;
        if (map_find(e, mk_kw(kw_message()), &out)) return out;
    }
    return NIL;
}

static Clove *prim_ex_data(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *e = argv[0];
    if (e != NIL && e->tag == CLOVE_MAP) {
        Clove *out;
        if (map_find(e, mk_kw(kw_data()), &out)) return out;
    }
    return NIL;
}

/* ── Atoms ── */

static Clove *as_atom(Clove *v, const char *what) {
    if (v == NIL || v->tag != CLOVE_ATOM) clove_error("%s: expected an atom, got %s", what, val_desc(v));
    return v;
}

static void atom_validate(CloveEnv *env, Clove *a, Clove *nv) {
    Clove *f = a->as.atom.validator;
    if (!f || f == NIL) return;
    Clove *args[1] = { nv };
    Clove *ok = apply(env, f, args, 1);
    if (ok == NIL || ok == FALSE) clove_error_cls("IllegalStateException", "Invalid reference state");
}

/* (atom x & {:keys [meta validator]}) */
static Clove *prim_atom(CloveEnv *env, Clove **argv, int nargs) {
    if (nargs < 1 || nargs % 2 == 0) clove_error("atom: expected a value and :meta/:validator options");
    Clove *a = alloc(CLOVE_ATOM);
    a->as.atom.value = argv[0];
    a->as.atom.watches = NIL;
    a->as.atom.validator = NIL;
    for (int i = 1; i + 1 < nargs; i += 2) {
        Clove *k = argv[i];
        if (k == mk_kw(intern("meta", 4))) {
            if (argv[i + 1] != NIL && argv[i + 1]->tag != CLOVE_MAP) clove_error("atom: :meta must be a map");
            a->meta = argv[i + 1] == NIL ? NULL : argv[i + 1];
        } else if (k == mk_kw(intern("validator", 9))) {
            a->as.atom.validator = argv[i + 1];
        }
    }
    atom_validate(env, a, argv[0]);
    return a;
}

/* (set-validator! a f) / (get-validator a) */
static Clove *prim_set_validator(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 2, "set-validator!");
    Clove *a = as_atom(argv[0], "set-validator!");
    if (argv[1] != NIL) {
        Clove *args[1] = { a->as.atom.value };
        Clove *ok = apply(env, argv[1], args, 1);
        if (ok == NIL || ok == FALSE) clove_error_cls("IllegalStateException", "Invalid reference state");
    }
    a->as.atom.validator = argv[1];
    return NIL;
}
static Clove *prim_get_validator(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 1, "get-validator");
    Clove *f = as_atom(argv[0], "get-validator")->as.atom.validator;
    return f ? f : NIL;
}

/* Call each watch as (f key atom old new), after the value has changed, as
 * Clojure's ARef.notifyWatches does. The map is snapshotted first, so a watch
 * that adds or removes watches affects the next change, not this one. */
static void atom_notify(CloveEnv *env, Clove *a, Clove *old, Clove *nv) {
    Clove *w = a->as.atom.watches;
    if (w == NIL) return;
    for (Clove *e = map_entry_list(w); e && e->tag == CLOVE_LIST; e = e->as.cons.tail) {
        Clove *args[4] = { e->as.cons.head->as.cons.head, a, old, nv };
        apply(env, e->as.cons.head->as.cons.tail, args, 4);
    }
}

/* (clove/atom-watches a) -> the {key fn} watch map; (clove/atom-watches! a m)
 * replaces it. add-watch / remove-watch (prelude) are built on these. */
static Clove *prim_atom_watches(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    return as_atom(argv[0], "add-watch")->as.atom.watches;
}
static Clove *prim_atom_set_watches(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *a = as_atom(argv[0], "add-watch");
    Clove *m = argv[1];
    if (m != NIL && m->tag != CLOVE_MAP) clove_error("add-watch: watch table must be a hash map");
    a->as.atom.watches = (m == NIL || m->as.map.count == 0) ? NIL : m;
    return a;
}

static Clove *prim_deref(CloveEnv *env, Clove **argv, int nargs) {
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_ATOM) return v->as.atom.value;
    if (v != NIL && v->tag == CLOVE_VAR) {     /* deref a Var -> its current value */
        Binding *b = root_find(env_root(env), v->as.var.name, NULL, false);
        return b ? b->value : NIL;
    }
    if (v != NIL && v->tag == CLOVE_MAP) {
        /* CloveDelay: force in C, independent of the multimethod table — a
         * library that redefines `deref` as a defmulti resets that table, so
         * delays must not depend on it. {:clove/type :CloveDelay :f thunk :v val} */
        Clove *ty;
        if (map_find(v, mk_kw(intern("clove/type", 10)), &ty) &&
            ty == mk_kw(intern("CloveDelay", 10))) {
            Clove *fa = NIL, *va = NIL;
            map_find(v, mk_kw(intern("f", 1)), &fa);
            map_find(v, mk_kw(intern("v", 1)), &va);
            if (fa != NIL && fa->tag == CLOVE_ATOM && fa->as.atom.value != NIL) {
                Clove *val = apply(env, fa->as.atom.value, NULL, 0);
                if (va != NIL && va->tag == CLOVE_ATOM) va->as.atom.value = val;
                fa->as.atom.value = NIL;
                return val;
            }
            return (va != NIL && va->tag == CLOVE_ATOM) ? va->as.atom.value : NIL;
        }
    }
    /* a deftype implementing deref/IDeref (e.g. SCI's Var) */
    Clove *out;
    /* (deref x timeout-ms timeout-val) — blocking refs (promise/future) carry
     * a clove/deref-timeout method; anything else falls through to plain deref
     * (an atom's value is always "already delivered"). */
    if (nargs >= 3 &&
        dispatch_deftype_method(env, v, "clove/deref-timeout", argv + 1, 2, &out))
        return out;
    if (dispatch_deftype_method(env, v, "deref", NULL, 0, &out)) return out;
    /* a scalar is clearly not derefable: surface the mistake rather than
     * silently returning it (which becomes a cryptic error downstream). */
    if (v != NIL) switch (v->tag) {
        case CLOVE_INT: case CLOVE_BIGINT: case CLOVE_DOUBLE: case CLOVE_RATIO: case CLOVE_BIGDEC:
        case CLOVE_STRING: case CLOVE_CHAR: case CLOVE_KEYWORD: case CLOVE_SYMBOL:
        case CLOVE_BOOL:
            clove_error("deref: %s is not derefable (expected an atom, var, or delay)",
                       val_type_name(v));
            break;
        default: break;
    }
    return v;   /* otherwise identity: @#'fn (var -> value) derefs to itself */
}

static Clove *prim_reset(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    /* a deftype with its own atom semantics (a `deref` + `clove/cas` method, e.g.
     * DataScript's Conn via extend-clj/deftype-atom): reset! = cas(@x, v). */
    if (argv[0] != NIL && argv[0]->tag == CLOVE_MAP) {
        Clove *old, *casout;
        if (dispatch_deftype_method(env, argv[0], "deref", NULL, 0, &old)) {
            Clove *cargs[2] = { old, argv[1] };
            if (dispatch_deftype_method(env, argv[0], "clove/cas", cargs, 2, &casout))
                return argv[1];
        }
    }
    Clove *a = as_atom(argv[0], "reset!");
    Clove *v = argv[1], *old = a->as.atom.value;
    atom_validate(env, a, v);
    a->as.atom.value = v;
    atom_notify(env, a, old, v);
    return v;
}

static Clove *prim_swap(CloveEnv *env, Clove **argv, int nargs) {
    /* (swap! a f x y) => sets a to (f @a x y), returns the new value. */
    /* deftype atom (Conn): new = (apply f @x args); cas(@x, new). */
    if (argv[0] != NIL && argv[0]->tag == CLOVE_MAP) {
        Clove *old;
        if (dispatch_deftype_method(env, argv[0], "deref", NULL, 0, &old)) {
            size_t b = vsp;
            vpush(old);
            for (int i = 2; i < nargs; i++) vpush(argv[i]);
            Clove *nv = apply(env, argv[1], &vstack[b], (int)(vsp - b));
            vsp = b;
            Clove *cargs[2] = { old, nv }, *casout;
            if (dispatch_deftype_method(env, argv[0], "clove/cas", cargs, 2, &casout))
                return nv;
        }
    }
    Clove *a = as_atom(argv[0], "swap!");
    Clove *f = argv[1];
    size_t base = vsp;
    vpush(a->as.atom.value);
    for (int i = 2; i < nargs; i++) vpush(argv[i]);
    Clove *old = a->as.atom.value;
    Clove *nv = apply(env, f, &vstack[base], (int)(vsp - base));
    vsp = base;
    atom_validate(env, a, nv);
    a->as.atom.value = nv;
    atom_notify(env, a, old, nv);
    return nv;
}

/* ── compare / sort ── */

/* Java's String.compareTo, which is what Clojure's `compare` uses on strings,
 * keywords and symbols: the difference of the first differing character, or
 * of the LENGTHS when one is a prefix of the other.
 *
 * Not strcmp. C specifies only strcmp's SIGN -- the magnitude is the libc's
 * business and differs by architecture: aarch64 glibc's word-at-a-time strcmp
 * returns 64 for ("b" "a") where x86 returns 1. And the prefix case was wrong
 * on EVERY platform, because strcmp compares against the NUL terminator:
 * (compare "a" "aa") gave 0 - 'a' = -97 where the JVM gives -1. x86 only
 * looked correct because glibc happens to return the byte difference there.
 *
 * Byte-wise, not codepoint-wise: identical to the JVM for ASCII, and since
 * UTF-8 preserves codepoint order the sign is right for any input. The
 * magnitude of a multi-byte mismatch is a byte difference rather than the
 * JVM's UTF-16 char difference; callers may only rely on the sign there. */
static int str_compare_n(const char *a, size_t la, const char *b, size_t lb) {
    size_t lim = la < lb ? la : lb;
    for (size_t i = 0; i < lim; i++) {
        int ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        if (ca != cb) return ca - cb;
    }
    if (la == lb) return 0;
    size_t d = la < lb ? lb - la : la - lb;
    int dd = d > (size_t)INT_MAX ? INT_MAX : (int)d;
    return la < lb ? -dd : dd;
}
static int str_compare(const char *a, const char *b) {
    return str_compare_n(a, strlen(a), b, strlen(b));
}

static int cmp_values(Clove *a, Clove *b) {
    if (a == b) return 0;
    if (a == NIL) return -1;          /* nil sorts first */
    if (b == NIL) return 1;
    bool a_num = CLOVE_ISNUM(a->tag), b_num = CLOVE_ISNUM(b->tag);
    if (a_num && b_num) return num_cmp(a, b);   /* exact for bigints/ratios */
    if (a->tag != b->tag) clove_error("compare: %s and %s are not comparable", val_desc(a), val_desc(b));
    switch (a->tag) {
        case CLOVE_STRING:  return str_compare_n(a->as.str, a->as.strx.nbytes,
                                                 b->as.str, b->as.strx.nbytes);
        case CLOVE_CHAR:    return a->as.chr - b->as.chr;
        case CLOVE_KEYWORD: return str_compare(a->as.kw, b->as.kw);
        case CLOVE_SYMBOL:  return str_compare(a->as.sym, b->as.sym);
        case CLOVE_BOOL:    return (int)a->as.b - (int)b->as.b;
        case CLOVE_VECTOR: case CLOVE_LIST: {
            /* Clojure's APersistentVector.compareTo orders by count FIRST,
             * then element-wise: (compare [2] [1 10]) is -1, not 1. */
            if (a->tag == CLOVE_VECTOR && b->tag == CLOVE_VECTOR) {
                size_t na = vec_len(a), nb = vec_len(b);
                if (na != nb) return na < nb ? -1 : 1;
            }
            Clove *sa = to_seq(a), *sb = to_seq(b);
            while (sa != NIL && sb != NIL) {
                int c = cmp_values(sa->as.cons.head, sb->as.cons.head);
                if (c) return c;
                sa = sa->as.cons.tail; sb = sb->as.cons.tail;
            }
            return sa != NIL ? 1 : sb != NIL ? -1 : 0;  /* shorter sorts first */
        }
        default: clove_error("compare: %s is not comparable", val_desc(a));
    }
    return 0;
}

static Clove *prim_compare(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int(cmp_values(argv[0], argv[1]));
}

/* ───── Sorted set/map (CLOVE_SORTED) ───────────────────────────────────── */

static Clove *mk_sorted(Clove *cmp, bool is_map) {
    Clove *s = alloc(CLOVE_SORTED);
    s->as.sorted.root = NIL;
    s->as.sorted.cmp = cmp;          /* NIL => default cmp_values */
    s->as.sorted.is_map = is_map;
    return s;
}


static int sorted_cmp_call(CloveEnv *env, Clove *coll, Clove *a, Clove *b) {
    Clove *cmp = coll->as.sorted.cmp;
    if (cmp == NIL) return cmp_values(a, b);
    Clove *args[2] = { a, b };
    Clove *r = apply(env, cmp, args, 2);
    if (r == NIL) return 0;
    if (r->tag == CLOVE_INT)    return r->as.i < 0 ? -1 : r->as.i > 0 ? 1 : 0;
    if (r->tag == CLOVE_BIGINT) return r->as.big.sign;   /* (fn [a b] (- a b)) over BigInts */
    if (r->tag == CLOVE_DOUBLE) return r->as.d < 0 ? -1 : r->as.d > 0 ? 1 : 0;
    if (is_truthy(r)) return -1;     /* boolean comparator: true => a before b */
    Clove *args2[2] = { b, a };
    return is_truthy(apply(env, cmp, args2, 2)) ? 1 : 0;
}

static Clove *mk_map_entry(Clove *k, Clove *v) {
    Clove *kv[2] = { k, v };
    return mk_vector(kv, 2);
}

/* ── weight-balanced (Adams') tree backing a sorted collection ──
 * Persistent: every insert/delete copies only the path it touches. DELTA bounds
 * the size ratio between siblings; GAMMA picks single vs double rotation. */
#define WBT_DELTA 3u
#define WBT_GAMMA 2u

static uint32_t tree_size(Clove *n) { return n == NIL ? 0 : n->as.tnode.size; }

static Clove *mk_tnode(Clove *l, Clove *key, Clove *val, Clove *r) {
    Clove *n = alloc(CLOVE_TNODE);
    n->as.tnode.left = l; n->as.tnode.right = r;
    n->as.tnode.key = key; n->as.tnode.val = val;
    n->as.tnode.size = tree_size(l) + tree_size(r) + 1;
    return n;
}

static Clove *tnode_balance(Clove *l, Clove *key, Clove *val, Clove *r) {
    uint32_t ln = tree_size(l), rn = tree_size(r);
    if (ln + rn <= 1) return mk_tnode(l, key, val, r);
    if (rn > WBT_DELTA * ln) {                  /* right heavy: rotate left */
        Clove *rl = r->as.tnode.left, *rr = r->as.tnode.right;
        if (tree_size(rl) < WBT_GAMMA * tree_size(rr))            /* single */
            return mk_tnode(mk_tnode(l, key, val, rl),
                            r->as.tnode.key, r->as.tnode.val, rr);
        return mk_tnode(mk_tnode(l, key, val, rl->as.tnode.left), /* double */
                        rl->as.tnode.key, rl->as.tnode.val,
                        mk_tnode(rl->as.tnode.right, r->as.tnode.key, r->as.tnode.val, rr));
    }
    if (ln > WBT_DELTA * rn) {                   /* left heavy: rotate right */
        Clove *ll = l->as.tnode.left, *lr = l->as.tnode.right;
        if (tree_size(lr) < WBT_GAMMA * tree_size(ll))            /* single */
            return mk_tnode(ll, l->as.tnode.key, l->as.tnode.val,
                            mk_tnode(lr, key, val, r));
        return mk_tnode(mk_tnode(ll, l->as.tnode.key, l->as.tnode.val, lr->as.tnode.left),
                        lr->as.tnode.key, lr->as.tnode.val,       /* double */
                        mk_tnode(lr->as.tnode.right, key, val, r));
    }
    return mk_tnode(l, key, val, r);
}

static Clove *tnode_insert(CloveEnv *env, Clove *coll, Clove *n, Clove *key, Clove *val) {
    if (n == NIL) return mk_tnode(NIL, key, val, NIL);
    int c = sorted_cmp_call(env, coll, key, n->as.tnode.key);
    if (c < 0) return tnode_balance(tnode_insert(env, coll, n->as.tnode.left, key, val),
                                    n->as.tnode.key, n->as.tnode.val, n->as.tnode.right);
    if (c > 0) return tnode_balance(n->as.tnode.left, n->as.tnode.key, n->as.tnode.val,
                                    tnode_insert(env, coll, n->as.tnode.right, key, val));
    if (!coll->as.sorted.is_map) return n;       /* set: keep existing element */
    return mk_tnode(n->as.tnode.left, key, val, n->as.tnode.right);  /* map: update */
}

static Clove *tnode_delete_min(Clove *n, Clove **ok, Clove **ov) {
    if (n->as.tnode.left == NIL) { *ok = n->as.tnode.key; *ov = n->as.tnode.val; return n->as.tnode.right; }
    return tnode_balance(tnode_delete_min(n->as.tnode.left, ok, ov),
                         n->as.tnode.key, n->as.tnode.val, n->as.tnode.right);
}
static Clove *tnode_delete_max(Clove *n, Clove **ok, Clove **ov) {
    if (n->as.tnode.right == NIL) { *ok = n->as.tnode.key; *ov = n->as.tnode.val; return n->as.tnode.left; }
    return tnode_balance(n->as.tnode.left, n->as.tnode.key, n->as.tnode.val,
                         tnode_delete_max(n->as.tnode.right, ok, ov));
}
/* join two subtrees of a removed node (the larger donates its extreme element). */
static Clove *tnode_glue(Clove *l, Clove *r) {
    if (l == NIL) return r;
    if (r == NIL) return l;
    Clove *k, *v;
    if (tree_size(l) > tree_size(r)) { Clove *nl = tnode_delete_max(l, &k, &v); return tnode_balance(nl, k, v, r); }
    Clove *nr = tnode_delete_min(r, &k, &v); return tnode_balance(l, k, v, nr);
}
static Clove *tnode_delete(CloveEnv *env, Clove *coll, Clove *n, Clove *key, bool *removed) {
    if (n == NIL) { *removed = false; return NIL; }
    int c = sorted_cmp_call(env, coll, key, n->as.tnode.key);
    if (c < 0) return tnode_balance(tnode_delete(env, coll, n->as.tnode.left, key, removed),
                                    n->as.tnode.key, n->as.tnode.val, n->as.tnode.right);
    if (c > 0) return tnode_balance(n->as.tnode.left, n->as.tnode.key, n->as.tnode.val,
                                    tnode_delete(env, coll, n->as.tnode.right, key, removed));
    *removed = true;
    return tnode_glue(n->as.tnode.left, n->as.tnode.right);
}

static Clove *sorted_clone(Clove *coll, Clove *root) {
    Clove *s = alloc(CLOVE_SORTED);
    s->as.sorted.root = root;
    s->as.sorted.cmp = coll->as.sorted.cmp;
    s->as.sorted.is_map = coll->as.sorted.is_map;
    s->meta = coll->meta;
    return s;
}

static uint32_t sorted_count(Clove *coll) { return tree_size(coll->as.sorted.root); }

/* set conj / map assoc: `val` is the element (set) or the raw value (map). */
static Clove *sorted_put(CloveEnv *env, Clove *coll, Clove *key, Clove *val) {
    return sorted_clone(coll, tnode_insert(env, coll, coll->as.sorted.root, key, val));
}
static Clove *sorted_remove(CloveEnv *env, Clove *coll, Clove *key) {
    bool removed = false;
    Clove *root = tnode_delete(env, coll, coll->as.sorted.root, key, &removed);
    return removed ? sorted_clone(coll, root) : coll;
}
static bool sorted_get(CloveEnv *env, Clove *coll, Clove *key, Clove **out) {
    for (Clove *n = coll->as.sorted.root; n != NIL; ) {
        int c = sorted_cmp_call(env, coll, key, n->as.tnode.key);
        if (c < 0) n = n->as.tnode.left;
        else if (c > 0) n = n->as.tnode.right;
        else { *out = n->as.tnode.val; return true; }
    }
    return false;
}
static bool sorted_contains(CloveEnv *env, Clove *coll, Clove *key) {
    Clove *out; return sorted_get(env, coll, key, &out);
}

/* in-order entries (set: elements; map: [k v] vectors) as a cons list. */
static void tnode_collect(Clove *coll, Clove *n, Clove ***t) {
    if (n == NIL) return;
    tnode_collect(coll, n->as.tnode.left, t);
    Clove *e = coll->as.sorted.is_map ? mk_map_entry(n->as.tnode.key, n->as.tnode.val) : n->as.tnode.key;
    **t = mk_cons(e, NIL);
    *t = &(**t)->as.cons.tail;
    tnode_collect(coll, n->as.tnode.right, t);
}
static Clove *sorted_entry_list(Clove *coll) {
    Clove *out = NIL, **t = &out;
    tnode_collect(coll, coll->as.sorted.root, &t);
    return out;
}

static Clove *prim_sorted_set(CloveEnv *env, Clove **argv, int nargs) {
    Clove *s = mk_sorted(NIL, false);
    for (int i = 0; i < nargs; i++) s = sorted_put(env, s, argv[i], argv[i]);
    return s;
}
static Clove *prim_sorted_set_by(CloveEnv *env, Clove **argv, int nargs) {
    Clove *s = mk_sorted(argv[0], false);
    for (int i = 1; i < nargs; i++) s = sorted_put(env, s, argv[i], argv[i]);
    return s;
}
static Clove *prim_sorted_map(CloveEnv *env, Clove **argv, int nargs) {
    Clove *m = mk_sorted(NIL, true);
    for (int i = 0; i + 1 < nargs; i += 2)
        m = sorted_put(env, m, argv[i], argv[i + 1]);
    return m;
}
static Clove *prim_sorted_map_by(CloveEnv *env, Clove **argv, int nargs) {
    Clove *m = mk_sorted(argv[0], true);
    for (int i = 1; i + 1 < nargs; i += 2)
        m = sorted_put(env, m, argv[i], argv[i + 1]);
    return m;
}

/* ── lazy in-order iteration ──
 * An iterator is a CLOVE_TNODE record: left = the collection, right = an
 * optional end test (NIL: none), key = the bound it compares against, size =
 * 1 for descending. The pending-node stack (a cons list) rides in the lazy
 * cell's `state`, so each chunk shares the rest of the walk. */
static Clove *tnode_push_spine(Clove *n, Clove *stack, bool rev) {
    for (; n != NIL; n = rev ? n->as.tnode.right : n->as.tnode.left)
        stack = mk_cons(n, stack);
    return stack;
}

/* Up to 32 entries off the stack, then a lazy cell for the rest. Stops for
 * good at the first entry that fails the end test. */
static Clove *sorted_iter_chunk(Clove *it, Clove *stack) {
    Clove *coll = it->as.tnode.left, *test = it->as.tnode.right;
    bool rev = it->as.tnode.size != 0;
    Clove *out = NIL, **t = &out;
    for (int k = 0; k < 32 && stack != NIL; k++) {
        Clove *n = stack->as.cons.head;
        stack = tnode_push_spine(rev ? n->as.tnode.left : n->as.tnode.right,
                                 stack->as.cons.tail, rev);
        if (test != NIL) {
            Clove *a[2] = { mk_int(sorted_cmp_call(gc_root_envs[0], coll, n->as.tnode.key,
                                                   it->as.tnode.key)), mk_int(0) };
            if (!is_truthy(apply(gc_root_envs[0], test, a, 2))) { stack = NIL; break; }
        }
        Clove *e = coll->as.sorted.is_map ? mk_map_entry(n->as.tnode.key, n->as.tnode.val)
                                          : n->as.tnode.key;
        *t = mk_cons(e, NIL);
        t = &(*t)->as.cons.tail;
    }
    if (stack != NIL) {
        Clove *l = alloc(CLOVE_LAZY);
        l->as.lazy.thunk = it;
        l->as.lazy.state = stack;
        *t = l;
    }
    return out;
}

static Clove *sorted_iter(Clove *coll, bool rev, Clove *test, Clove *key) {
    Clove *it = alloc(CLOVE_TNODE);
    it->as.tnode.left = coll;
    it->as.tnode.right = test;
    it->as.tnode.key = key;
    it->as.tnode.val = NIL;
    it->as.tnode.size = rev;
    return it;
}

/* (seq coll) / (rseq coll), lazily. */
static Clove *sorted_seq(Clove *coll, bool rev) {
    if (coll->as.sorted.root == NIL) return NIL;
    Clove *stack = tnode_push_spine(coll->as.sorted.root, NIL, rev);
    return sorted_iter_chunk(sorted_iter(coll, rev, NIL, NIL), stack);
}

/* Clojure's seqFrom: the node stack for a walk starting at the first entry
 * >= key (ascending) or <= key (descending), found in O(log n). NIL if none. */
static Clove *sorted_seek(Clove *coll, Clove *key, bool rev) {
    Clove *stack = NIL;
    for (Clove *n = coll->as.sorted.root; n != NIL; ) {
        int c = sorted_cmp_call(gc_root_envs[0], coll, key, n->as.tnode.key);
        if (c == 0) { stack = mk_cons(n, stack); break; }
        if (rev ? c > 0 : c < 0) { stack = mk_cons(n, stack); n = rev ? n->as.tnode.right : n->as.tnode.left; }
        else n = rev ? n->as.tnode.left : n->as.tnode.right;
    }
    return stack;
}

/* Clojure's (if (include e) s (next s)) on a node stack: drop the first
 * entry when its key fails the test. */
static Clove *sorted_skip_unless(Clove *coll, Clove *stack, bool rev, Clove *test, Clove *key) {
    Clove *n = stack->as.cons.head;
    Clove *a[2] = { mk_int(sorted_cmp_call(gc_root_envs[0], coll, n->as.tnode.key, key)), mk_int(0) };
    if (is_truthy(apply(gc_root_envs[0], test, a, 2))) return stack;
    return tnode_push_spine(rev ? n->as.tnode.left : n->as.tnode.right, stack->as.cons.tail, rev);
}

static bool is_root_fn(Clove *f, const char *name) {
    Clove *r = env_lookup_maybe(gc_root_envs[0], name);
    return r != NULL && r == f;
}

/* (subseq sc test key) / (subseq sc t1 k1 t2 k2), and rsubseq: Clojure's
 * definitions, step for step (nil where it has when-let, () where it ends in
 * take-while). A start bound seeks in O(log n); an end bound ends the lazy
 * walk at the first entry past it. */
static Clove *sorted_subseq(CloveEnv *env, Clove **argv, int nargs, bool rev) {
    (void)env;
    need_nargs(nargs, 3, "subseq");
    Clove *coll = argv[0];
    if (coll == NIL) return NIL;
    if (coll->tag != CLOVE_SORTED) clove_error("subseq: not a sorted collection");
    if (nargs >= 5) {
        Clove *st = argv[1], *sk = argv[2], *et = argv[3], *ek = argv[4];
        /* subseq seeks from the start key, rsubseq from the end key */
        Clove *ft = rev ? et : st, *fk = rev ? ek : sk;   /* first-entry test */
        Clove *wt = rev ? st : et, *wk = rev ? sk : ek;   /* take-while test */
        Clove *stack = sorted_seek(coll, fk, rev);
        if (stack == NIL) return NIL;
        stack = sorted_skip_unless(coll, stack, rev, ft, fk);
        Clove *s = sorted_iter_chunk(sorted_iter(coll, rev, wt, wk), stack);
        return s == NIL ? EMPTY : s;
    }
    Clove *test = argv[1], *key = argv[2];
    bool seek = rev ? (is_root_fn(test, "<") || is_root_fn(test, "<="))
                    : (is_root_fn(test, ">") || is_root_fn(test, ">="));
    if (!seek) {                         /* take-while from the near end */
        Clove *stack = tnode_push_spine(coll->as.sorted.root, NIL, rev);
        Clove *s = sorted_iter_chunk(sorted_iter(coll, rev, test, key), stack);
        return s == NIL ? EMPTY : s;
    }
    Clove *stack = sorted_seek(coll, key, rev);
    if (stack == NIL) return NIL;
    stack = sorted_skip_unless(coll, stack, rev, test, key);
    return sorted_iter_chunk(sorted_iter(coll, rev, NIL, NIL), stack);
}
static Clove *prim_subseq(CloveEnv *env, Clove **argv, int nargs) {
    return sorted_subseq(env, argv, nargs, false);
}
static Clove *prim_rsubseq(CloveEnv *env, Clove **argv, int nargs) {
    return sorted_subseq(env, argv, nargs, true);
}

/* (rseq v): a vector or sorted collection, backwards; nil when empty. */
static Clove *prim_rseq(CloveEnv *env, Clove **argv, int nargs) {
    need_nargs(nargs, 1, "rseq");
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_SORTED) return sorted_seq(v, true);
    if (v != NIL && v->tag == CLOVE_VECTOR) {
        Clove *out = NIL;
        for (size_t i = 0; i < vec_len(v); i++) out = mk_cons(vec_nth(v, i), out);
        return out;
    }
    Clove *r = prim_reverse(env, argv, nargs);
    return seq1(r);
}

static Clove *prim_vec(CloveEnv *env, Clove **argv, int nargs);
/* (subvec v start) / (subvec v start end): an O(1) slice of v. */
static Clove *prim_subvec(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 2, "subvec");
    Clove *v = argv[0];
    if (v == NIL || v->tag != CLOVE_VECTOR) {    /* lenient: any seqable */
        Clove *a[1] = { v };
        v = prim_vec(env, a, 1);
    }
    int64_t n = (int64_t)vec_len(v);
    int64_t st = as_int(argv[1], "subvec");
    int64_t en = nargs > 2 ? as_int(argv[2], "subvec") : n;
    if (st < 0 || en > n || st > en)
        clove_error_cls("IndexOutOfBoundsException", "subvec: %lld to %lld out of bounds for length %lld",
                        (long long)st, (long long)en, (long long)n);
    return vec_slice(v, (size_t)st, (size_t)en);
}

/* qsort has no context parameter; the interpreter is single-threaded — but a
 * comparator (or the key fn it calls) can itself call sort, so the globals
 * MUST be handled re-entrantly: the adapter snapshots them at entry (a nested
 * sort inside the first apply would otherwise clobber them before the
 * tie-break apply — that was a NULL-fn segfault), and prim_sort saves and
 * restores the outer sort's values around its own qsort. */
static CloveEnv *g_sort_env;
static Clove *g_sort_fn;

static int sort_adapter(const void *pa, const void *pb) {
    Clove *a = *(Clove *const *)pa, *b = *(Clove *const *)pb;
    CloveEnv *env = g_sort_env;           /* snapshot: survive nested sorts */
    Clove *fn = g_sort_fn;
    if (!fn) return cmp_values(a, b);
    Clove *two[2] = {a, b};
    Clove *r = apply(env, fn, two, 2);
    g_sort_env = env; g_sort_fn = fn;    /* restore after a possible nested sort */
    if (r != NIL && r->tag == CLOVE_INT) return r->as.i < 0 ? -1 : r->as.i > 0 ? 1 : 0;
    if (r != NIL && r->tag == CLOVE_BIGINT) return r->as.big.sign;
    /* Boolean comparator: (f a b) true => a first; tie-break with (f b a). */
    if (is_truthy(r)) return -1;
    Clove *two2[2] = {b, a};
    Clove *r2 = apply(env, fn, two2, 2);
    g_sort_env = env; g_sort_fn = fn;
    return is_truthy(r2) ? 1 : 0;
}

static Clove *prim_sort(CloveEnv *env, Clove **argv, int nargs) {
    /* (sort coll) or (sort comparator coll) — returns a list. */
    Clove *fn = NULL, *coll;
    if (nargs > 1) {
        fn = argv[0];
        coll = argv[1];
    } else coll = argv[0];
    Clove *s = to_seq(coll);
    /* volatile: `arr` is malloc'd — INVISIBLE to the conservative scan — and
     * for maps/sets to_seq builds a FRESH entry chain reachable only through
     * this local. A clove comparator allocates on every qsort comparison; if
     * -O2 dead-codes `s` after the fill loop, a mid-sort collection frees the
     * entries still sitting in arr (2016-AoC-p04: sort-by over frequencies —
     * the long-standing "-O2-only" crash). The old comment claimed the
     * elements stayed rooted via coll; for non-list colls that was false. */
    Clove * volatile s_keep = s;
    size_t n = list_len(s);
    Clove **arr = xmalloc(sizeof(Clove *) * (n ? n : 1));
    size_t i = 0;
    for (Clove *l = s; l && l->tag == CLOVE_LIST; l = l->as.cons.tail) arr[i++] = l->as.cons.head;
    CloveEnv *saved_env = g_sort_env;     /* re-entrancy: we may BE the nested sort */
    Clove *saved_fn = g_sort_fn;
    g_sort_env = env; g_sort_fn = fn;
    qsort(arr, n, sizeof(Clove *), sort_adapter);
    g_sort_env = saved_env; g_sort_fn = saved_fn;
    (void)s_keep;                        /* pins the chain through the sort */
    Clove *out = n == 0 ? EMPTY : NIL;   /* (sort []) => () */
    for (size_t j = n; j > 0; j--) out = mk_cons(arr[j - 1], out);
    free(arr);
    return out;
}

/* ── coercions ── */

static Clove *prim_vec(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *a[2] = { mk_empty_vec(), NULL };
    Clove *t = prim_transient(NULL, a, 1);
    int tag = argv[0] == NIL ? CLOVE_NIL : argv[0]->tag;
    if (tag == CLOVE_LIST || tag == CLOVE_LAZY) {
        /* walk advancing the root slot: a lazy source is collected behind
         * the cursor instead of being realized whole first (to_seq) */
        for (Clove *l = seq1_slot(&argv[0]); l != NIL; l = seq1_slot(&argv[0])) {
            a[0] = t; a[1] = l->as.cons.head;
            prim_conj_bang(NULL, a, 2);
            argv[0] = l->as.cons.tail;
        }
    } else {
        for (Clove *l = to_seq(argv[0]); l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
            a[0] = t; a[1] = l->as.cons.head;
            prim_conj_bang(NULL, a, 2);
        }
    }
    a[0] = t;
    return prim_persistent_bang(NULL, a, 1);
}

static const char *as_named(Clove *v, const char *what) {
    if (v != NIL) {
        if (v->tag == CLOVE_KEYWORD) return v->as.kw;
        if (v->tag == CLOVE_SYMBOL) return v->as.sym;
        if (v->tag == CLOVE_STRING) return v->as.str;
    }
    clove_error("%s: expected a string, keyword, or symbol", what);
    return NULL;
}

static Clove *prim_name(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *n = as_named(argv[0], "name");
    /* a symbol/keyword ns/foo has name "foo"; a string and the lone "/" division
     * symbol are returned verbatim. */
    if (argv[0] != NIL && argv[0]->tag != CLOVE_STRING) {
        const char *slash = strchr(n, '/');
        if (slash && slash != n && slash[1] != '\0')
            return mk_str(slash + 1, strlen(slash + 1));
    }
    return mk_str(n, strlen(n));
}

/* Byte length of a name from as_named: a string's own length (it may hold
 * NUL bytes), else the C string's. */
static size_t named_len(Clove *x, const char *n) {
    return x != NIL && x->tag == CLOVE_STRING ? x->as.strx.nbytes : strlen(n);
}

static Clove *prim_keyword(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    /* (keyword \a) => nil, like Clojure — keyword rejects chars. */
    if (argv[0] != NIL && argv[0]->tag == CLOVE_CHAR) return NIL;
    if (nargs >= 2) {                       /* (keyword ns name) => :ns/name */
        const char *nm = as_named(argv[1], "keyword");
        if (argv[0] == NIL) return mk_kw(intern(nm, named_len(argv[1], nm)));  /* nil ns: bare kw */
        const char *ns = as_named(argv[0], "keyword");
        size_t ln = named_len(argv[0], ns), lm = named_len(argv[1], nm);
        char *buf = xmalloc(ln + lm + 2);
        memcpy(buf, ns, ln); buf[ln] = '/';
        memcpy(buf + ln + 1, nm, lm); buf[ln + lm + 1] = '\0';
        Clove *r = mk_kw(intern(buf, ln + lm + 1));
        free(buf);
        return r;
    }
    const char *n = as_named(argv[0], "keyword");
    return mk_kw(intern(n, named_len(argv[0], n)));
}

/* string/symbol/keyword -> its name; a non-named, non-nil value (e.g. what
 * clove's var-less `resolve` returns where Clojure would yield a Var) is coerced
 * via its printed form, so (symbol (resolve s)) doesn't crash. nil still errors. */
static const char *symbol_name_of(Clove *x) {
    if (x != NIL && (x->tag == CLOVE_STRING || x->tag == CLOVE_SYMBOL ||
                     x->tag == CLOVE_KEYWORD))
        return as_named(x, "symbol");
    if (x == NIL) return as_named(x, "symbol");   /* keep the Clojure-like error */
    /* A non-named value where Clojure would have a Var (e.g. (symbol (resolve
     * s))). Give it a qualified, deliberately non-(clojure|cljs).core name so
     * callers that branch on (namespace it) treat it as a foreign var rather
     * than a core one — and it never looks like a bare resolvable symbol. */
    return intern("clove.opaque/var", 16);
}

static Clove *prim_symbol(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    /* (symbol name) or (symbol ns name) — a nil ns yields the bare name */
    if (nargs >= 2 && argv[0] != NIL) {
        const char *ns = as_named(argv[0], "symbol");
        const char *nm = symbol_name_of(argv[1]);
        return mk_sym(intern_qual(ns, nm));
    }
    Clove *x = nargs >= 2 ? argv[1] : argv[0];
    const char *n = symbol_name_of(x);
    return mk_sym(intern(n, x->tag == CLOVE_STRING ? named_len(x, n) : strlen(n)));
}

static Clove *prim_quot(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    need_nargs(nargs, 2, "quot");
    return num_qrm(argv[0], argv[1], 'q', "quot");
}

/* ── strings ── */

/* A java.io.File is {:clove/type :File :path "..."}; anything taking a path
 * string takes a File too. */
static Clove *file_path_of(Clove *v) {
    Clove *ty, *p;
    if (v != NIL && v->tag == CLOVE_MAP && map_find(v, mk_kw(intern("clove/type", 10)), &ty) &&
        ty == mk_kw(intern("File", 4)) && map_find(v, mk_kw(intern("path", 4)), &p) &&
        p != NIL && p->tag == CLOVE_STRING) return p;
    return NULL;
}

static char *as_str(Clove *v, const char *what) {
    if (v == NIL) clove_error_cls("NullPointerException", "%s: expected a string, got nil", what);
    if (v->tag != CLOVE_STRING) {
        Clove *p = file_path_of(v);
        if (p) return p->as.str;
        clove_error("%s: expected a string", what);
    }
    return v->as.str;
}

/* Byte-level string accessors: strings index/count by codepoint everywhere
 * else, but bundling and HTTP framing need the raw UTF-8 bytes. */
static Clove *prim_str_nbytes(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    as_str(argv[0], "clove/str-nbytes*");
    return mk_int(argv[0]->as.strx.nbytes);
}
static Clove *prim_str_bytes(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *s = as_str(argv[0], "clove/str-bytes*");
    uint32_t n = argv[0]->as.strx.nbytes;
    Clove *v = mk_empty_vec();
    for (uint32_t i = 0; i < n; i++) v = vec_conj1(v, mk_int((unsigned char)s[i]));
    return v;
}

/* (clove/bytes->str* seq-of-byte-values) — decode UTF-8 bytes (signed or
 * unsigned) into a string: (String. bytes). */
static Clove *prim_bytes_to_str(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    SBuf sb = {0};
    sb_grow(&sb, 1); sb.data[0] = '\0';
    for (Clove *l = to_seq(argv[0]); l && l->tag == CLOVE_LIST; l = l->as.cons.tail) {
        int64_t b = as_int(l->as.cons.head, "String.");
        sb_putc(&sb, (char)(unsigned char)(b & 0xFF));
    }
    Clove *r = mk_str(sb.data, sb.len);
    free(sb.data);
    return r;
}

static Clove *prim_subs(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    as_str(argv[0], "subs");                 /* type check */
    Clove *sv = argv[0];
    size_t len = str_cp_count(sv);           /* codepoint indices, like count */
    int64_t start = as_int(argv[1], "subs");
    int64_t end = nargs > 2
        ? as_int(argv[2], "subs") : (int64_t)len;
    if (start < 0 || end < start || (size_t)end > len)
        clove_error_cls("IndexOutOfBoundsException", "subs: start %lld, end %lld out of bounds for length %zu",
                   (long long)start, (long long)end, len);
    size_t b0 = str_cp_to_byte(sv, (size_t)start);
    size_t b1 = str_cp_to_byte(sv, (size_t)end);
    return mk_str(sv->as.str + b0, b1 - b0);
}

#define STR_MAP_FN(NAME, XFORM) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; \
        char *s = as_str(argv[0], #NAME); \
        Clove *r = mk_str(s, argv[0]->tag == CLOVE_STRING ? argv[0]->as.strx.nbytes : strlen(s)); \
        for (char *c = r->as.str, *e = c + r->as.strx.nbytes; c < e; c++) *c = (char)XFORM((unsigned char)*c); \
        return r; \
    }

STR_MAP_FN(upper_case, toupper)
STR_MAP_FN(lower_case, tolower)

static Clove *prim_trim(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *s = as_str(argv[0], "trim");
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) n--;
    return mk_str(s, n);
}

static Clove *prim_re_split(CloveEnv *env, Clove **argv, int nargs);

/* A pattern is a string tagged {:regex true} (re-pattern / #"..."), the same
 * test the printer uses — any other metadata leaves it a plain string. */
static bool str_is_regex(Clove *v) {
    Clove *rg;
    return v != NIL && v->tag == CLOVE_STRING && v->meta &&
           map_find(v->meta, mk_kw(intern("regex", 5)), &rg) && is_truthy(rg);
}

static Clove *prim_split(CloveEnv *env, Clove **argv, int nargs) {
    /* (str/split s sep) — regex when sep is a #"..." literal or came
     * through re-pattern (meta-tagged); plain strings split literally. */
    if (str_is_regex(argv[1]))
        return prim_re_split(env, argv, nargs);
    (void)env;
    char *s = as_str(argv[0], "split");
    char *sep = as_str(argv[1], "split");
    size_t seplen = strlen(sep);
    if (seplen == 0) clove_error("split: empty separator");
    Clove *parts = NIL, **t = &parts;  /* build as list (stack-rooted), then vec */
    const char *p = s;
    for (;;) {
        const char *hit = strstr(p, sep);
        size_t n = hit ? (size_t)(hit - p) : strlen(p);
        *t = mk_cons(mk_str(p, n), NIL);
        t = &(*t)->as.cons.tail;
        if (!hit) break;
        p = hit + seplen;
    }
    Clove *one[1] = {parts};
    return prim_vec(env, one, 1);
}

#define STR_PRED(NAME, EXPR) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; \
        char *s = as_str(argv[0], #NAME); \
        char *sub = as_str(argv[1], #NAME); \
        size_t sl = strlen(s), bl = strlen(sub); \
        (void)sl; (void)bl; \
        return mk_bool(EXPR); \
    }

STR_PRED(starts_with, strncmp(s, sub, bl) == 0)
STR_PRED(ends_with,   bl <= sl && strcmp(s + sl - bl, sub) == 0)
STR_PRED(includes,    strstr(s, sub) != NULL)

/* (clove/str-starts-at? s prefix i) → does s have prefix at codepoint index i?
 * No substring allocation — backs String.startsWith(prefix, toffset) and the
 * peg battery's literal matcher. Out-of-range i (like Java) is just false. */
static Clove *prim_starts_at(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    as_str(argv[0], "str-starts-at?");
    char *sub = as_str(argv[1], "str-starts-at?");
    int64_t i = as_int(argv[2], "str-starts-at?");
    Clove *sv = argv[0];
    if (i < 0 || (size_t)i > str_cp_count(sv)) return mk_bool(false);
    size_t b0 = str_cp_to_byte(sv, (size_t)i), bl = strlen(sub);
    if (b0 + bl > sv->as.strx.nbytes) return mk_bool(false);
    return mk_bool(memcmp(sv->as.str + b0, sub, bl) == 0);
}

/* (str/index-of s sub [from]) → first index at/after from, or nil. */
/* (str/index-of "..." \c) is valid in Clojure — a char search value. */
static char *strval_or_char(Clove *v, char buf[5], const char *what) {
    if (v != NIL && v->tag == CLOVE_CHAR) {
        int cp = v->as.chr, n = 0;
        if (cp < 0x80) buf[n++] = (char)cp;
        else if (cp < 0x800) { buf[n++] = (char)(0xC0|(cp>>6)); buf[n++] = (char)(0x80|(cp&0x3F)); }
        else if (cp < 0x10000) { buf[n++] = (char)(0xE0|(cp>>12)); buf[n++] = (char)(0x80|((cp>>6)&0x3F)); buf[n++] = (char)(0x80|(cp&0x3F)); }
        else { buf[n++] = (char)(0xF0|(cp>>18)); buf[n++] = (char)(0x80|((cp>>12)&0x3F)); buf[n++] = (char)(0x80|((cp>>6)&0x3F)); buf[n++] = (char)(0x80|(cp&0x3F)); }
        buf[n] = '\0';
        return buf;
    }
    return as_str(v, what);
}

static Clove *prim_index_of(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (argv[0] != NIL && argv[0]->tag != CLOVE_STRING) clove_error("str/index-of: expected a string, got %s", val_desc(argv[0]));
    char *s = as_str(argv[0], "str/index-of");
    char cb[5];
    char *sub = strval_or_char(argv[1], cb, "str/index-of");
    size_t ncp = str_cp_count(argv[0]);
    int64_t fromi = nargs > 2 ? as_int(argv[2], "str/index-of") : 0;
    if (fromi < 0) fromi = 0;
    if ((size_t)fromi > ncp) return NIL;
    char *hit = strstr(s + str_cp_to_byte(argv[0], (size_t)fromi), sub);
    return hit ? mk_int((int64_t)str_byte_to_cp(argv[0], (size_t)(hit - s))) : NIL;
}

static Clove *prim_blank_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v == NIL) return TRUE;
    char *s = as_str(v, "blank?");
    for (; *s; s++) if (!isspace((unsigned char)*s)) return FALSE;
    return TRUE;
}

/* ── file IO ── */

/* Embedded virtual files for self-contained bundles. A bundle registers its
 * script's transitive .clj dependencies here; slurp checks this table before
 * the filesystem, so require/load-file resolve embedded files even when no
 * vendor/ or share dir is present. Empty in a normal clove → no effect. */
typedef struct { const char *name; const char *data; } CloveEmbeddedFile;
static const CloveEmbeddedFile *clove_embedded;
static int clove_n_embedded;

/* Match by exact name or by a '/'-bounded suffix, so a registered
 * "clojure/test.clj" satisfies a lookup of "./clojure/test.clj",
 * "vendor/clojure/test.clj", etc. (the paths require/ builds from *load-path*). */
static const char *embedded_lookup(const char *path) {
    size_t pl = strlen(path);
    for (int i = 0; i < clove_n_embedded; i++) {
        const char *name = clove_embedded[i].name;
        size_t nl = strlen(name);
        if (pl == nl && !strcmp(path, name)) return clove_embedded[i].data;
        if (pl > nl && path[pl - nl - 1] == '/' && !strcmp(path + pl - nl, name))
            return clove_embedded[i].data;
    }
    return NULL;
}

/* Append the rest of f to sb; sb->data is non-NULL and NUL-terminated after. */
static void sb_read_all(SBuf *sb, FILE *f) {
    size_t n;
    do {
        sb_grow(sb, 4096);
        n = fread(sb->data + sb->len, 1, 4096, f);
        sb->len += n;
    } while (n > 0);
    sb->data[sb->len] = '\0';
}

/* "path (strerror)", the JVM's FileNotFoundException message. */
static void io_fail(const char *cls, const char *path, int e) {
    clove_error_cls(cls, "%s (%s)", path, strerror(e));
}

static Clove *prim_slurp(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *path = as_str(argv[0], "slurp");
    const char *emb = embedded_lookup(path);
    if (emb) return mk_str(emb, strlen(emb));   /* bundled dependency */
    FILE *f = fopen(path, "rb");
    if (!f) io_fail("FileNotFoundException", path, errno);
    SBuf sb = {0};
    sb_read_all(&sb, f);
    int e = ferror(f) ? errno : 0;   /* a directory opens fine, then fails with EISDIR */
    fclose(f);
    if (e) { free(sb.data); io_fail("FileNotFoundException", path, e); }
    Clove *r = mk_str(sb.data, sb.len);
    free(sb.data);
    return r;
}

static Clove *prim_spit(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *path = as_str(argv[0], "spit");
    if (nargs < 2) clove_error("spit: expected a path and content");
    Clove *content = argv[1];
    bool append = false;
    for (int i = 2; i + 1 < nargs; i += 2)
        if (argv[i] == mk_kw(intern("append", 6)) && argv[i + 1] != NIL && argv[i + 1] != FALSE)
            append = true;
    SBuf sb = {0};
    str_to(&sb, content);
    FILE *f = fopen(path, append ? "ab" : "wb");
    if (!f) { free(sb.data); io_fail("FileNotFoundException", path, errno); }
    int e = 0;
    if (sb.len && fwrite(sb.data, 1, sb.len, f) != sb.len) e = errno;
    free(sb.data);
    if (fclose(f) != 0 && !e) e = errno;   /* buffered data hits the disk here */
    if (e) clove_error_cls("IOException", "%s", strerror(e));
    return NIL;
}

/* (clove/file-op* op path [arg]) — the java.io.File operations behind the
 * File shims: :exists :dir? :file? :length :mtime :delete :mkdir :mkdirs
 * :list :rename :abs :canread :canwrite :tmp (path = prefix, arg = suffix). */
static int mkdir1(const char *p) {
#ifdef _WIN32
    return mkdir(p);
#else
    return mkdir(p, 0777);
#endif
}
static Clove *prim_file_op(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 2 || argv[0] == NIL || argv[0]->tag != CLOVE_KEYWORD)
        clove_error("clove/file-op*: expected an op keyword and a path");
    const char *op = argv[0]->as.kw;
    char *path = as_str(argv[1], "clove/file-op*");
    struct stat st;
    bool have = stat(path, &st) == 0;
    if (!strcmp(op, "exists")) return mk_bool(have);
    if (!strcmp(op, "dir?")) return mk_bool(have && S_ISDIR(st.st_mode));
    if (!strcmp(op, "file?")) return mk_bool(have && S_ISREG(st.st_mode));
    if (!strcmp(op, "length")) return mk_int(have && !S_ISDIR(st.st_mode) ? (int64_t)st.st_size : 0);
    if (!strcmp(op, "mtime")) return mk_int(have ? (int64_t)st.st_mtime * 1000 : 0);
    if (!strcmp(op, "canread")) return mk_bool(have && access(path, R_OK) == 0);
    if (!strcmp(op, "canwrite")) return mk_bool(have && access(path, W_OK) == 0);
    if (!strcmp(op, "delete")) {
        if (!have) return FALSE;
        return mk_bool((S_ISDIR(st.st_mode) ? rmdir(path) : remove(path)) == 0);
    }
    if (!strcmp(op, "mkdir")) return mk_bool(!have && mkdir1(path) == 0);
    if (!strcmp(op, "mkdirs")) {
        if (have) return FALSE;
        size_t n = strlen(path);
        char *buf = xmalloc(n + 1);
        memcpy(buf, path, n + 1);
        for (size_t i = 1; i <= n; i++) {
            bool sep = buf[i] == '/' || buf[i] == '\0';
#ifdef _WIN32
            sep = sep || buf[i] == '\\';
#endif
            if (sep) {
                /* a prefix that can't be made may still exist or be a drive
                 * ("D:" fails stat on Windows): only the final dir decides */
                char c = buf[i]; buf[i] = '\0';
                struct stat s2;
                if (stat(buf, &s2) != 0) (void)mkdir1(buf);
                buf[i] = c;
            }
        }
        free(buf);
        struct stat s3;
        return mk_bool(stat(path, &s3) == 0 && S_ISDIR(s3.st_mode));
    }
    if (!strcmp(op, "list")) {
        if (!have || !S_ISDIR(st.st_mode)) return NIL;
        DIR *d = opendir(path);
        if (!d) return NIL;
        Clove *out = mk_empty_vec();
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            out = vec_conj1(out, mk_str(de->d_name, strlen(de->d_name)));
        }
        closedir(d);
        return out;
    }
    if (!strcmp(op, "rename")) {
        if (nargs < 3) clove_error("clove/file-op* :rename needs a target");
        return mk_bool(rename(path, as_str(argv[2], "renameTo")) == 0);
    }
    if (!strcmp(op, "abs")) {
        if (path[0] == '/'
#ifdef _WIN32
            || (path[0] && path[1] == ':')
#endif
            ) return mk_str(path, strlen(path));
        char cwd[4096];
        if (!getcwd(cwd, sizeof cwd)) return mk_str(path, strlen(path));
        SBuf sb = {0};
        sb_puts(&sb, cwd);
        if (strcmp(path, ".") != 0) {
            sb_putc(&sb, '/');
            sb_puts(&sb, path);
        }
        Clove *r = mk_str(sb.data, sb.len);
        free(sb.data);
        return r;
    }
    if (!strcmp(op, "tmp")) {
        const char *suffix = (nargs > 2 && argv[2] != NIL) ? as_str(argv[2], "createTempFile") : ".tmp";
        const char *dir = getenv("TMPDIR");
#ifdef _WIN32
        if (!dir) dir = getenv("TEMP");
        if (!dir) dir = ".";
#else
        if (!dir) dir = "/tmp";
#endif
        for (int attempt = 0; attempt < 100; attempt++) {
            char name[4096];
            snprintf(name, sizeof name, "%s/%s%u%s", dir, path,
                     (unsigned)rand() ^ ((unsigned)rand() << 15), suffix);
#ifdef _WIN32
            struct stat st;     /* msvcrt fopen has no "x" (exclusive) mode */
            FILE *f = stat(name, &st) == 0 ? NULL : fopen(name, "wb");
#else
            FILE *f = fopen(name, "wbx");
#endif
            if (f) { fclose(f); return mk_str(name, strlen(name)); }
        }
        clove_error_cls("IOException", "createTempFile: could not create a file in %s", dir);
    }
    clove_error("clove/file-op*: unknown op :%s", op);
    return NIL;
}

/* (clove/mtime* path) → file mtime in milliseconds, or nil if missing.
 * Millisecond resolution so the clerk file watcher sees rapid saves. */
static Clove *prim_mtime(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *path = as_str(argv[0], "clove/mtime*");
    struct stat st;
    if (stat(path, &st) != 0) return NIL;
#ifdef _WIN32
    return mk_int((int64_t)st.st_mtime * 1000);   /* second resolution only */
#else
    return mk_int((int64_t)st.st_mtim.tv_sec * 1000
                  + st.st_mtim.tv_nsec / 1000000);
#endif
}

/* (flush) → flush the interpreter's stdout. */
static Clove *prim_flush(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    fflush(COUT);
    return NIL;
}

/* (read-line) → next line from stdin (no trailing newline), nil at EOF. */
static Clove *prim_read_line(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    char buf[4096];
    SBuf sb = {0};
    gc_idle_fd(0);
    for (;;) {                       /* loop: a line may exceed one buffer */
        if (!fgets(buf, sizeof buf, stdin)) {
            if (sb.len == 0) { free(sb.data); return NIL; }
            break;                   /* EOF ends an unterminated last line */
        }
        size_t len = strlen(buf);
        if (len && buf[len - 1] == '\n') { buf[len - 1] = '\0'; sb_puts(&sb, buf); break; }
        sb_puts(&sb, buf);
    }
    Clove *res = mk_str(sb.data ? sb.data : "", sb.len);
    free(sb.data);
    return res;
}

/* (clove/stdin-slurp*) → the rest of stdin as a string ("" at EOF): `(slurp *in*)`. */
static Clove *prim_stdin_slurp(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    SBuf sb = {0};
    gc_idle_fd(0);
    sb_read_all(&sb, stdin);
    Clove *res = mk_str(sb.data, sb.len);
    free(sb.data);
    return res;
}

/* (clove/isatty*) → true when stdout is a terminal (color/prompt gating). */
static Clove *prim_isatty(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    return mk_bool(isatty(1));
}

/* Raw terminal input for TUIs, the same termios recipe the REPL's line editor
 * uses (rl_raw_enter below) but exposed as natives so a script can own the
 * screen without the FFI. Three primitives, decoded in Clojure, not here:
 *
 *   (clove/raw-mode* bool)  enter/leave raw mode; false when stdin isn't a tty.
 *                          An atexit hook restores the terminal even if the
 *                          script dies with an uncaught error mid-screen.
 *   (clove/read-key*)       block for one keypress and return its bytes as a
 *                          string: one UTF-8 character (all its continuation
 *                          bytes), or a whole escape sequence ("\e[A" for Up).
 *                          nil on EOF. An ESC that is followed by nothing
 *                          within 30ms is a lone Escape.
 *   (clove/term-size*)      [rows cols], [24 80] when unknown. */
#ifndef _WIN32
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/select.h>
static struct termios raw_orig;
static bool raw_active = false, raw_atexit = false;
static void raw_restore(void) {
    if (raw_active) { tcsetattr(0, TCSAFLUSH, &raw_orig); raw_active = false; }
}
#endif
static Clove *prim_raw_mode(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
#ifdef _WIN32
    (void)argv; (void)nargs; return FALSE;
#else
    bool on = nargs > 0 && argv[0] != NIL && argv[0] != FALSE;
    if (!on) { raw_restore(); return TRUE; }
    if (raw_active) return TRUE;
    if (tcgetattr(0, &raw_orig) == -1) return FALSE;    /* not a tty */
    struct termios raw = raw_orig;
    raw.c_iflag &= (tcflag_t)~(ICRNL | IXON);            /* Enter is \r, ^S/^Q are keys */
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | ISIG | IEXTEN);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &raw) == -1) return FALSE;
    raw_active = true;
    if (!raw_atexit) { atexit(raw_restore); raw_atexit = true; }
    return TRUE;
#endif
}
#ifndef _WIN32
/* one byte, or -1 on EOF/error */
static int raw_getc(void) {
    unsigned char c;
    ssize_t n;
    do { n = read(0, &c, 1); } while (n == -1 && errno == EINTR);
    return n == 1 ? c : -1;
}
/* is a byte waiting on stdin within ms milliseconds? */
static bool raw_pending(int ms) {
    fd_set fds; FD_ZERO(&fds); FD_SET(0, &fds);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    return select(1, &fds, NULL, NULL, &tv) > 0;
}
#endif
static Clove *prim_read_key(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
#ifdef _WIN32
    return NIL;
#else
    char buf[32]; size_t n = 0;
    gc_idle_fd(0);
    int c = raw_getc();
    if (c < 0) return NIL;
    buf[n++] = (char)c;
    if (c == 0x1b) {
        /* escape sequence: gather what arrives promptly (CSI "\e[...", SS3
           "\eO..."), stopping at the final byte (0x40-0x7e) after a CSI */
        while (n < sizeof buf - 1 && raw_pending(30)) {
            int d = raw_getc();
            if (d < 0) break;
            buf[n++] = (char)d;
            bool csi = n >= 2 && buf[1] == '[';
            if (n >= 3 && (csi ? (d >= 0x40 && d <= 0x7e) : true)) break;
        }
    } else if (c >= 0xc0) {
        /* UTF-8 lead byte: 110xxxxx=1, 1110xxxx=2, 11110xxx=3 continuations */
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
        while (more-- > 0 && n < sizeof buf - 1) {
            int d = raw_getc();
            if (d < 0) break;
            buf[n++] = (char)d;
        }
    }
    return mk_str(buf, n);
#endif
}
static Clove *prim_term_size(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    int64_t rows = 24, cols = 80;
#ifndef _WIN32
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        rows = ws.ws_row; cols = ws.ws_col;
    }
#endif
    Clove *items[2] = { mk_int(rows), mk_int(cols) };
    return mk_vector(items, 2);
}

/* (clove/now-ms*) → monotonic milliseconds as a double (for `time`). */
static Clove *prim_now_ms(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
#ifdef _WIN32
    LARGE_INTEGER freq, ctr;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&ctr);
    return mk_double((double)ctr.QuadPart * 1000.0 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return mk_double((double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6);
#endif
}

/* (clove/now-us*) -> WALL-CLOCK microseconds since the Unix epoch, as an int.
 * Deliberately separate from now-ms*, which is CLOCK_MONOTONIC: monotonic is
 * the right clock for measuring durations (timers, deadlines -- it cannot jump
 * when NTP steps the clock) but its origin is boot, not 1970, so it can never
 * answer "what time is it". int64 holds epoch micros until AD 294247. Returned
 * as an integer, not a double: at this magnitude a double's ulp is ~0.5us
 * (2^-52 * 2^41 ms), so microseconds would not survive the round trip. */
static Clove *prim_now_us(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);           /* 100ns ticks since 1601-01-01 */
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    return mk_int((int64_t)(t / 10u) - 11644473600000000LL);  /* 1601 -> 1970 */
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return mk_int((int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000);
#endif
}

/* (clove/getpid) -> this process's id, as an int. Native rather than the
 * libc.clj FFI binding, so it needs no require, costs no dlopen, and works
 * on Windows -- where getpid() lives in <process.h> rather than <unistd.h>,
 * so GetCurrentProcessId is used instead of relying on the mingw shim. */
static Clove *prim_getpid(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
#ifdef _WIN32
    return mk_int((int64_t)GetCurrentProcessId());
#else
    return mk_int((int64_t)getpid());
#endif
}

/* Seed for rand(): wall-clock micros mixed with the pid, so processes started
 * in the same second (a shell loop, parallel jobs) get different streams.
 * Seconds alone made `(shuffle ...)` / `(rand)` repeat across such runs. */
static unsigned rng_seed(void) {
    uint64_t t, pid;
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    t = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    pid = (uint64_t)GetCurrentProcessId();
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    t = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    pid = (uint64_t)getpid();
#endif
    uint64_t h = (t ^ (pid << 32) ^ pid) * 0x9E3779B97F4A7C15u;  /* spread bits */
    return (unsigned)(h ^ (h >> 32));
}

/* (clove/getuid) -> the real user id; 0 on Windows, which has no uid. Used to
 * give each user a private scratch dir for the FFI module cache. */
static Clove *prim_getuid(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
#ifdef _WIN32
    return mk_int(0);
#else
    return mk_int((int64_t)getuid());
#endif
}

/* (clove/exit* n) -> terminate the process with status n. System/exit is
 * defined on top of this. Streams are flushed first: exit() flushes stdio
 * but clove may hold buffered output of its own. */
static Clove *prim_exit(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int code = nargs > 0 ? (int)as_int(argv[0], "clove/exit*") : 0;
    if (clove_interactive)
        clove_error("System/exit: would exit %d, but a REPL/nREPL session is "
                   "not terminated; evaluation unwinds instead", code);
    fflush(stdout);
    fflush(stderr);
    exit(code);
}

/* (clove/sleep-ms* ms) → sleep this many milliseconds (csp timeouts). */
static Clove *prim_sleep_ms(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 1) return NIL;
    double ms = as_num(argv[0]);
    if (ms <= 0) return NIL;
    uint64_t t0 = mono_ms();
    gc_idle();
    ms -= (double)(mono_ms() - t0);
    if (ms <= 0) return NIL;
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000.0);
    ts.tv_nsec = (long)((ms - (double)ts.tv_sec * 1000.0) * 1e6);
    nanosleep(&ts, NULL);
#endif
    return NIL;
}

/* (clove/poll-fds* fds events timeout-ms) → readiness vector for the csp event
 * loop. fds/events are parallel vectors; event bit 1 = wait-readable, bit 2 =
 * wait-writable. Returns a vector of ints with bit 1 set when readable (or the
 * peer hung up / errored, so a parked reader wakes to see EOF) and bit 2 when
 * writable. timeout-ms: 0 polls, -1 blocks until something is ready. */
static Clove *prim_poll_fds(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 3) clove_error("clove/poll-fds*: (fds events timeout-ms)");
    if (argv[0]->tag != CLOVE_VECTOR || argv[1]->tag != CLOVE_VECTOR)
        clove_error("clove/poll-fds*: fds and events must be vectors");
    size_t n = vec_len(argv[0]);
    int timeout = (int)as_int(argv[2], "poll-fds*");
    if (n == 0) { (void)timeout; return mk_vector(NULL, 0); }
    struct pollfd *pfd = xmalloc(sizeof(struct pollfd) * n);
    for (size_t i = 0; i < n; i++) {
        int ev = (int)as_int(vec_nth(argv[1], i), "poll-fds*");
        pfd[i].fd = (int)as_int(vec_nth(argv[0], i), "poll-fds*");
        pfd[i].events = (short)(((ev & 1) ? POLLIN : 0) | ((ev & 2) ? POLLOUT : 0));
        pfd[i].revents = 0;
    }
    if (timeout != 0) gc_idle();
    poll(pfd, (nfds_t)n, timeout);
    /* revents are 0..3 — all smallints (immortal), so building the result
     * vector triggers no GC hazard for the in-flight item array. */
    Clove **items = xmalloc(sizeof(Clove *) * n);
    for (size_t i = 0; i < n; i++) {
        int re = 0;
        if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) re |= 1;
        if (pfd[i].revents & POLLOUT) re |= 2;
        items[i] = mk_int(re);
    }
    Clove *out = mk_vector(items, n);
    free(items);
    free(pfd);
    return out;
}

/* (clove/epoch*) → unix seconds (libc.clj's now-epoch; the C time symbol
 * must not be FFI-bound by name — it would shadow the core time macro). */
static Clove *prim_epoch(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    return mk_int((int64_t)time(NULL));
}

/* (clove/dir?* path) → true if path exists and is a directory. */
static Clove *prim_dir_p(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *path = as_str(argv[0], "clove/dir?*");
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? TRUE : FALSE;
}

/* (clove/list-dir* path) → vector of entry names (sans . and ..), or nil
 * if path is unreadable / not a directory. */
static Clove *prim_list_dir(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *path = as_str(argv[0], "clove/list-dir*");
    DIR *d = opendir(path);
    if (!d) return NIL;
    Clove *v = mk_empty_vec();
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        v = vec_conj1(v, mk_str(e->d_name, strlen(e->d_name)));
    }
    closedir(d);
    return v;
}

/* ── printing variants ── */

static Clove *print_args(CloveEnv *env, Clove **argv, int nargs, bool readably, bool newline) {
    SBuf sb = {0};
    bool first = true;
    for (int ai_ = 0; ai_ < nargs; ai_++) {
        if (!first) sb_putc(&sb, ' ');
        first = false;
        print_to(&sb, argv[ai_], readably);
    }
    if (newline) sb_putc(&sb, '\n');
    emit_out(env, sb.data ? sb.data : "", sb.len);
    free(sb.data);
    return NIL;
}

static Clove *prim_pr(CloveEnv *env, Clove **argv, int nargs)    { return print_args(env, argv, nargs, true, false); }
static Clove *prim_prn(CloveEnv *env, Clove **argv, int nargs)   { return print_args(env, argv, nargs, true, true); }
static Clove *prim_print(CloveEnv *env, Clove **argv, int nargs) { return print_args(env, argv, nargs, false, false); }


/* ── format / string-replace / regex string ops ── */

/* Pad a formatted number per a printf flag/width spec ("08", "-10", "+",
 * " "; any ".prec" is already applied): '+'/' ' prefix a non-negative
 * number, '0' zero-fills after the sign (numeric values only), '-' left-
 * justifies, otherwise right-justify with spaces. */
static void fmt_pad_num(SBuf *out, const char *num, const char *spec, bool numeric) {
    bool left = false, plus = false, space = false, zero = false;
    const char *f = spec;
    for (; *f && strchr("-+ 0#", *f); f++) {
        if (*f == '-') left = true;
        else if (*f == '+') plus = true;
        else if (*f == ' ') space = true;
        else if (*f == '0') zero = true;
    }
    size_t width = (size_t)atoi(f);
    const char *sign = "";
    if (*num == '-') { sign = "-"; num++; }
    else if (numeric && plus) sign = "+";
    else if (numeric && space) sign = " ";
    size_t len = strlen(sign);
    for (const char *q = num; *q; q++) len += ((unsigned char)*q & 0xC0) != 0x80;   /* codepoints */
    size_t pad = width > len ? width - len : 0;
    if (!left && !(zero && numeric)) for (size_t i = 0; i < pad; i++) sb_putc(out, ' ');
    sb_puts(out, sign);
    if (!left && zero && numeric) for (size_t i = 0; i < pad; i++) sb_putc(out, '0');
    sb_puts(out, num);
    if (left) for (size_t i = 0; i < pad; i++) sb_putc(out, ' ');
}

/* Java's ',' flag: group the integer digits of a formatted number. */
static void fmt_group(SBuf *out, const char *num) {
    const char *p = num;
    if (*p == '-' || *p == '+') sb_putc(out, *p++);
    size_t nd = 0;
    while (isdigit((unsigned char)p[nd])) nd++;
    for (size_t i = 0; i < nd; i++) {
        if (i && (nd - i) % 3 == 0) sb_putc(out, ',');
        sb_putc(out, p[i]);
    }
    sb_puts(out, p + nd);
}

static Clove *prim_format(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *fmt = as_str(argv[0], "format");
    int ai = 1;
    SBuf out = {0};
    sb_grow(&out, 1); out.data[0] = '\0';
    for (const char *f = fmt; *f; ) {
        if (*f != '%') { sb_putc(&out, *f++); continue; }
        f++;
        if (*f == '%') { sb_putc(&out, '%'); f++; continue; }
        if (*f == 'n') { sb_putc(&out, '\n'); f++; continue; }
        /* explicit argument index: %2$s */
        int argidx = -1;
        { const char *q = f; int n = 0;
          while (isdigit((unsigned char)*q)) n = n * 10 + (*q++ - '0');
          if (q > f && *q == '$') { argidx = n; f = q + 1; } }
        char spec[20]; int si = 0;
        bool group = false;
        while (*f && strchr("-+ 0#.,0123456789", *f) && si < 16) {
            if (*f == ',') { group = true; f++; continue; }
            spec[si++] = *f++;
        }
        spec[si] = '\0';
        char conv = *f++;
        if (!conv) clove_error("format: dangling %%");
        Clove *v;
        if (argidx >= 1) {
            if (argidx >= nargs) clove_error_cls("MissingFormatArgumentException", "Format specifier '%%%d$%c'", argidx, conv);
            v = argv[argidx];
        } else {
            if (ai >= nargs) clove_error_cls("MissingFormatArgumentException", "Format specifier '%%%s%c'", spec, conv);
            v = argv[ai++];
        }
        char cfmt[32];
        if (v == NIL && conv != 'b' && conv != 'B' && conv != 'n') {   /* Java: null */
            bool up = isupper((unsigned char)conv) != 0;
            const char *dot = strchr(spec, '.');
            char pspec[20]; size_t pl = dot ? (size_t)(dot - spec) : strlen(spec);
            memcpy(pspec, spec, pl); pspec[pl] = '\0';
            fmt_pad_num(&out, up ? "NULL" : "null", pspec, false);
            continue;
        }
        if (group && (conv == 'd' || conv == 'f') && v != NIL &&
            (v->tag == CLOVE_INT || v->tag == CLOVE_DOUBLE || v->tag == CLOVE_BIGDEC || v->tag == CLOVE_BIGINT)) {
            /* format bare (precision only), group, then pad to the width */
            char sub[24]; const char *dot = strchr(spec, '.');
            Clove *fargs[2] = { NULL, v };
            snprintf(sub, sizeof sub, "%%%s%c", dot ? dot : "", conv);
            fargs[0] = mk_str(sub, strlen(sub));
            Clove *raw = prim_format(env, fargs, 2);
            SBuf g = {0};
            fmt_group(&g, raw->as.str);
            char pspec[20]; size_t pl = dot ? (size_t)(dot - spec) : strlen(spec);
            memcpy(pspec, spec, pl); pspec[pl] = '\0';
            fmt_pad_num(&out, g.data, pspec, true);
            free(g.data);
            continue;
        }
        switch (conv) {
            case 'b': case 'B': {
                const char *bs = (v == NIL || v == FALSE) ? "false" : "true";
                fmt_pad_num(&out, conv == 'B' ? (bs[0] == 't' ? "TRUE" : "FALSE") : bs, spec, false);
                break;
            }
            case 'c': case 'C': {
                SBuf t = {0};
                if (v != NIL && v->tag == CLOVE_CHAR) sb_put_utf8(&t, conv == 'C' && v->as.chr < 128 ? toupper(v->as.chr) : v->as.chr);
                else if (v != NIL && v->tag == CLOVE_INT) sb_put_utf8(&t, (int32_t)v->as.i);
                else if (v == NIL) sb_puts(&t, "null");
                else clove_error_cls("IllegalFormatConversionException", "c != %s", val_type_name(v));
                fmt_pad_num(&out, t.data, spec, false);
                free(t.data);
                break;
            }
            case 's': case 'S': {
                SBuf t = {0};
                str_to(&t, v);
                if (conv == 'S')
                    for (size_t k = 0; k < t.len; k++) t.data[k] = (char)toupper((unsigned char)t.data[k]);
                if (si == 0) {  /* no width/precision: append directly, any length */
                    sb_putn(&out, t.data ? t.data : "", t.len);
                    free(t.data);
                    break;
                }
                const char *dot = strchr(spec, '.');
                if (dot && t.data) {   /* precision: at most that many codepoints */
                    size_t keep = (size_t)atoi(dot + 1), b = 0;
                    for (size_t n = 0; b < t.len && n < keep; n++)
                        do b++; while (b < t.len && ((unsigned char)t.data[b] & 0xC0) == 0x80);
                    t.len = b; t.data[b] = '\0';
                }
                char pspec[20]; size_t pl = dot ? (size_t)(dot - spec) : strlen(spec);
                memcpy(pspec, spec, pl); pspec[pl] = '\0';
                fmt_pad_num(&out, t.data ? t.data : "", pspec, false);
                free(t.data);
                break;
            }
            case 'h': case 'H': {
                char hb[16]; snprintf(hb, sizeof hb, conv == 'h' ? "%x" : "%X", (unsigned)clove_hash(v));
                fmt_pad_num(&out, v == NIL ? "null" : hb, spec, false);
                break;
            }
            case 'd': case 'x': case 'X': case 'o':
                /* %x with a pre-formatted string (e.g. an md5 hex digest
                 * standing in for BigInteger): zero-pad and pass through. */
                if (v != NIL && v->tag == CLOVE_STRING && (conv == 'x' || conv == 'X')) {
                    size_t want = (size_t)atoi(*spec == '0' ? spec + 1 : spec);
                    for (size_t k = strlen(v->as.str); k < want; k++) sb_putc(&out, '0');
                    sb_puts(&out, v->as.str);
                    break;
                }
                if (v->tag != CLOVE_INT && v->tag != CLOVE_BIGINT)
                    clove_error_cls("IllegalFormatConversionException", "%c != %s", conv, val_type_name(v));
                if (v->tag == CLOVE_BIGINT && conv != 'o') {   /* any magnitude */
                    char *d;
                    if (conv == 'd') d = big_to_decimal(v);
                    else {
                        d = xmalloc(v->as.big.n * 8 + 3);
                        char *w = d;
                        if (v->as.big.sign < 0) *w++ = '-';
                        uint32_t k = v->as.big.n;
                        bool up = conv == 'X';
                        w += sprintf(w, up ? "%X" : "%x", k ? (unsigned)v->as.big.mag[--k] : 0u);
                        for (; k > 0; ) w += sprintf(w, up ? "%08X" : "%08x", (unsigned)v->as.big.mag[--k]);
                    }
                    fmt_pad_num(&out, d, spec, true);
                    free(d);
                    break;
                }
                {
                    long long n = (long long)as_int(v, "format");
                    /* "%02x" of a byte (there is no byte type): two digits, as Java */
                    if ((conv == 'x' || conv == 'X') && strcmp(spec, "02") == 0 && n < 0 && n >= -128) n &= 0xff;
                    snprintf(cfmt, sizeof cfmt, "%%%sll%c", spec, conv);
                    sb_printf(&out, cfmt, n);
                }
                break;
            case 'f': case 'e': case 'E': case 'g': case 'G':
                /* Java formats a BigDecimal's %f from its exact value, HALF_UP:
                 * (format "%.2f" 1.005M) is "1.01", where the double 1.005 is
                 * really 1.00499... and gives "1.00". Width and '-' still
                 * apply; the result is padded like any string. */
                if (v != NIL && v->tag == CLOVE_DOUBLE && (isnan(v->as.d) || isinf(v->as.d))) {
                    /* Java spells these NaN / Infinity, never C's nan / inf */
                    fmt_pad_num(&out, isnan(v->as.d) ? "NaN" : v->as.d < 0 ? "-Infinity" : "Infinity",
                                spec, false);
                    break;
                }
                /* A double's %f is Java's too: round its SHORTEST decimal
                 * form (what (str d) prints) HALF_UP, not C's exact binary
                 * expansion -- (format "%.1f" 0.25) is "0.3" and
                 * (format "%.20f" 0.1) has no ...555 tail. Same path as a
                 * BigDecimal, which Java formats from its exact value. */
                Clove *bdv = NULL;
                if (conv == 'f' && v != NIL && v->tag == CLOVE_BIGDEC) bdv = v;
                else if (conv == 'f' && v != NIL && v->tag == CLOVE_DOUBLE) {
                    SBuf ds = {0};
                    format_double(&ds, v->as.d);
                    bdv = bd_parse(ds.data, ds.len);
                    free(ds.data);
                }
                if (bdv) {
                    const char *dot = strchr(spec, '.');
                    int64_t prec = dot ? atoi(dot + 1) : 6;
                    SBuf num = {0};
                    Clove *rv = bd_round_half_up(bdv, prec);
                    /* Java keeps the sign of a negative value that rounds to
                     * zero: (format "%.3f" -8.1E-7M) is "-0.000" */
                    bool negz = v->tag == CLOVE_DOUBLE ? signbit(v->as.d) != 0
                                                       : big_cmp(v->as.bigdec.u, mk_int(0)) < 0;
                    if (big_is_zero(rv->as.bigdec.u) && negz) sb_putc(&num, '-');
                    bd_print_plain(&num, rv);
                    fmt_pad_num(&out, num.data, spec, true);
                    free(num.data);
                    break;
                }
                /* Java's %g keeps trailing zeros -- (format "%.4g" 2.0) is
                 * "2.000", not C's "2". C spells that as the '#' flag, so add
                 * it for g/G; f and e already agree between the two. */
                if (conv == 'g' || conv == 'G')
                    snprintf(cfmt, sizeof cfmt, "%%#%s%c", spec, conv);
                else
                    snprintf(cfmt, sizeof cfmt, "%%%s%c", spec, conv);
                sb_printf(&out, cfmt, as_num(v));
                break;
            default:
                clove_error("format: unsupported conversion %%%c", conv);
        }
    }
    Clove *r = mk_str(out.data, out.len);
    free(out.data);
    return r;
}

static Clove *prim_re_replace(CloveEnv *env, Clove **argv, int nargs);

static Clove *prim_str_replace(CloveEnv *env, Clove **argv, int nargs) {
    /* (str/replace s match replacement). A #"..." / re-pattern match (a
     * meta-tagged string) does regex replacement with $1..$9 group refs in the
     * replacement; a plain string matches literally. Mirrors Clojure's dispatch
     * and matches how str/split already treats its separator. */
    if (str_is_regex(argv[1]))
        return prim_re_replace(env, argv, nargs);
    (void)env;
    char *s = as_str(argv[0], "replace");
    char *m = as_str(argv[1], "replace");
    char *r = as_str(argv[2], "replace");
    size_t mlen = strlen(m);
    SBuf out = {0};
    sb_grow(&out, 1); out.data[0] = '\0';
    const char *p = s;
    if (mlen == 0) {
        /* Java: the empty string matches before every character and at the
         * end -- (str/replace "ab" "" "-") is "-a-b-" */
        for (;;) {
            sb_puts(&out, r);
            if (!*p) break;
            sb_putc(&out, *p++);
            while (((unsigned char)*p & 0xC0) == 0x80) sb_putc(&out, *p++);   /* rest of the codepoint */
        }
        Clove *res0 = mk_str(out.data, out.len);
        free(out.data);
        return res0;
    }
    for (;;) {
        const char *hit = strstr(p, m);
        if (!hit) { sb_puts(&out, p); break; }
        while (p < hit) sb_putc(&out, *p++);
        sb_puts(&out, r);
        p += mlen;
    }
    Clove *res = mk_str(out.data, out.len);
    free(out.data);
    return res;
}

/* Append replacement text, expanding $0..$9 to capture groups; $$ => $;
 * a backslash escapes the next char (\$ => literal $, \\ => literal \). */
static void rx_subst(SBuf *out, const char *repl) {
    for (const char *r = repl; *r; r++) {
        if (*r == '\\' && r[1]) { sb_putc(out, r[1]); r++; continue; }
        if (*r == '$' && r[1] == '$') { sb_putc(out, '$'); r++; continue; }
        if (*r == '$' && isdigit((unsigned char)r[1])) {
            int g = r[1] - '0';
            r++;
            if (rx_cap_s[g] && rx_cap_e[g] && rx_cap_e[g] >= rx_cap_s[g])
                for (const char *c = rx_cap_s[g]; c < rx_cap_e[g]; c++) sb_putc(out, *c);
            continue;
        }
        sb_putc(out, *r);
    }
}

/* The value passed to a replacement FUNCTION: the matched string when the
 * pattern has no groups, else [match g1 .. gn] (nil for non-participating). */
static Clove *rx_match_value(int ngroups) {
    /* ngroups counts group 0; ==1 means no user groups (pass the match string) */
    if (ngroups == 1)
        return mk_str(rx_cap_s[0], (size_t)(rx_cap_e[0] - rx_cap_s[0]));
    Clove *v = mk_empty_vec();
    for (int g = 0; g < ngroups; g++)
        v = vec_conj1(v, (rx_cap_s[g] && rx_cap_e[g] && rx_cap_e[g] >= rx_cap_s[g])
                         ? mk_str(rx_cap_s[g], (size_t)(rx_cap_e[g] - rx_cap_s[g])) : NIL);
    return v;
}

/* (clove/re-find-at pat s pos) → [start end [whole g1 ..]] (codepoint
 * offsets) for the first match at or after codepoint pos, or nil — the
 * stateful java.util.regex.Matcher behind re-matcher / re-find / re-groups. */
static Clove *prim_re_find_at(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    char *pat = as_str(argv[0], "re-find");
    char *s = as_str(argv[1], "re-find");
    int64_t pos = as_int(argv[2], "re-find");
    const char *start = s;
    int64_t cp = 0;
    while (cp < pos && *start) { utf8_next(&start); cp++; }
    if (cp < pos) return NIL;
    Rx *pool; int ngroups;
    Rx *prog = rx_compile(pat, &pool, &ngroups);
    rx_str_begin = s;
    for (;;) {
        rx_reset_caps();
        rx_cap_s[0] = start;
        if (rx_m(prog, start)) {
            rx_cap_e[0] = rx_match_end;
            int64_t ecp = cp;
            for (const char *q = start; q < rx_match_end; ) { utf8_next(&q); ecp++; }
            Clove *g = mk_empty_vec();
            for (int k = 0; k < ngroups; k++)
                g = vec_conj1(g, (rx_cap_s[k] && rx_cap_e[k] && rx_cap_e[k] >= rx_cap_s[k])
                                 ? mk_str(rx_cap_s[k], (size_t)(rx_cap_e[k] - rx_cap_s[k])) : NIL);
            free(pool);
            Clove *items[3] = { mk_int(cp), mk_int(ecp), g };
            return mk_vector(items, 3);
        }
        if (!*start) break;
        utf8_next(&start); cp++;
    }
    free(pool);
    return NIL;
}

static Clove *prim_re_replace(CloveEnv *env, Clove **argv, int nargs) {
    /* (re-replace s pattern replacement) — all matches. replacement is a string
     * ($1..$9 group refs) or a function (called with the match / [match g1..]). */
    (void)nargs;
    char *s = as_str(argv[0], "re-replace");
    char *pat = as_str(argv[1], "re-replace");
    Clove *replv = argv[2];
    bool is_fn = replv != NIL && (replv->tag == CLOVE_FN || replv->tag == CLOVE_NATIVE);
    char *repl = is_fn ? NULL : as_str(argv[2], "re-replace");
    Rx *pool; int ngroups;
    Rx *prog = rx_compile(pat, &pool, &ngroups);
    rx_str_begin = s;
    SBuf out = {0};
    sb_grow(&out, 1); out.data[0] = '\0';
    const char *p = s;
    while (*p) {
        rx_reset_caps();
        rx_cap_s[0] = p;
        if (rx_m(prog, p)) {
            const char *mend = rx_match_end;          /* save: a fn may clobber rx_* */
            rx_cap_e[0] = mend;
            if (is_fn) {
                Clove *mv = rx_match_value(ngroups);
                sb_puts(&out, as_str(apply(env, replv, &mv, 1), "replace fn"));
                rx_str_begin = s;                     /* restore after the call */
            } else rx_subst(&out, repl);
            if (mend > p) { p = mend; continue; }
            /* empty match: emit one codepoint and advance to avoid looping */
            { const char *q = p; utf8_next(&q); while (p < q) sb_putc(&out, *p++); }
        } else {
            const char *q = p; utf8_next(&q); while (p < q) sb_putc(&out, *p++);
        }
    }
    /* A trailing empty match at end-of-string still substitutes
     * ((re-replace "ab" "x*" "-") => "-a-b-", as in Clojure). */
    rx_reset_caps();
    rx_cap_s[0] = p;
    if (rx_m(prog, p) && rx_match_end == p) {
        rx_cap_e[0] = p;
        if (is_fn) {
            Clove *mv = rx_match_value(ngroups);
            sb_puts(&out, as_str(apply(env, replv, &mv, 1), "replace fn"));
        } else rx_subst(&out, repl);
    }
    free(pool);
    Clove *res = mk_str(out.data, out.len);
    free(out.data);
    return res;
}

static Clove *prim_re_split(CloveEnv *env, Clove **argv, int nargs) {
    /* (split s pattern [limit]) — Java/Clojure semantics: zero-width matches
     * split between chars (empty pattern → chars); limit=0 (default) drops
     * trailing empties, limit>0 caps the count, limit<0 keeps trailing empties.
     * A no-match returns [s] (so (split "" #",") => [""]). */
    (void)env;
    char *s = as_str(argv[0], "re-split");
    char *pat = as_str(argv[1], "re-split");
    long limit = (nargs > 2) ? (long)as_int(argv[2], "split") : 0;
    Rx *pool; int ngroups;
    Rx *prog = rx_compile(pat, &pool, &ngroups);
    rx_str_begin = s;
    Clove *segs = NIL, **t = &segs;
    size_t nsegs = 0;
    bool any_match = false;
    const char *seg = s, *p = s, *end = s + strlen(s);
    while (*p) {
        if (limit > 0 && (long)nsegs == limit - 1) break;  /* last seg keeps the rest */
        rx_reset_caps(); rx_cap_s[0] = p;
        if (rx_m(prog, p)) {
            any_match = true;
            const char *mend = rx_match_end;
            if (mend > p) {                                /* non-empty match */
                *t = mk_cons(mk_str(seg, (size_t)(p - seg)), NIL); t = &(*t)->as.cons.tail; nsegs++;
                p = mend; seg = p;
            } else if (p == s) { utf8_next(&p); }          /* zero-width at index 0: skip */
            else {                                         /* zero-width between chars */
                *t = mk_cons(mk_str(seg, (size_t)(p - seg)), NIL); t = &(*t)->as.cons.tail; nsegs++;
                seg = p; utf8_next(&p);
            }
        } else utf8_next(&p);
    }
    *t = mk_cons(mk_str(seg, (size_t)(end - seg)), NIL); nsegs++;   /* final segment */
    free(pool);
    size_t keep = nsegs;
    if (limit == 0 && any_match) {                         /* drop trailing empties */
        keep = 0; size_t i = 0;
        for (Clove *l = segs; l && l->tag == CLOVE_LIST; l = l->as.cons.tail, i++)
            if (l->as.cons.head->as.str[0]) keep = i + 1;
    }
    Clove *v = mk_empty_vec();
    size_t i = 0;
    for (Clove *l = segs; l && l->tag == CLOVE_LIST && i < keep; l = l->as.cons.tail, i++)
        v = vec_conj1(v, l->as.cons.head);
    return v;
}

/* ── math / random ── */

#define MATH1(NAME, FN) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; \
        return mk_double(FN(as_num(argv[0]))); \
    }

/* Two-arg double->double, same shape as MATH1. */
#define MATH2(NAME, FN) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; (void)nargs; \
        return mk_double(FN(as_num(argv[0]), as_num(argv[1]))); \
    }

MATH1(sqrt, sqrt)
MATH1(cbrt, cbrt)
MATH1(floor, floor)
MATH1(ceil, ceil)
MATH1(trunc, trunc)

/* Java's Math.signum: -1.0/0.0/1.0, but NaN and both zeros pass through
 * unchanged (so (signum -0.0) is -0.0, not 0.0). C has no signum(). */
static double c_signum(double x) {
    if (x != x || x == 0.0) return x;
    return x > 0.0 ? 1.0 : -1.0;
}
MATH1(signum, c_signum)

/* trigonometric */
MATH1(sin, sin)
MATH1(cos, cos)
MATH1(tan, tan)
MATH1(asin, asin)
MATH1(acos, acos)
MATH1(atan, atan)

/* hyperbolic */
MATH1(sinh, sinh)
MATH1(cosh, cosh)
MATH1(tanh, tanh)
MATH1(asinh, asinh)
MATH1(acosh, acosh)
MATH1(atanh, atanh)

/* exponential / logarithmic — expm1/log1p stay accurate near 0 */
MATH1(exp, exp)
MATH1(expm1, expm1)
MATH1(log, log)
MATH1(log10, log10)
MATH1(log2, log2)
MATH1(log1p, log1p)

/* statistical / special functions */
MATH1(erf, erf)         /* Gaussian error function */
MATH1(erfc, erfc)       /* complementary error function, 1 - erf(x) */
MATH1(gamma, tgamma)    /* Γ(x), the generalized factorial */
MATH1(loggamma, lgamma) /* log|Γ(x)|, stable for large x */

MATH2(pow, pow)
MATH2(atan2, atan2)     /* note arg order: (atan2 y x) */
MATH2(hypot, hypot)     /* sqrt(x*x + y*y) without overflow */

static Clove *prim_round(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    /* Java's Math.round: half toward +infinity (-2.5 → -2), NaN → 0, and
     * saturating at the long range. Not floor(x + 0.5): that sum rounds
     * 0.49999999999999994 up to 1. */
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_INT) return v;
    double d = as_num(v);
    if (isnan(d)) return mk_int(0);
    double r = floor(d);
    if (d - r >= 0.5) r += 1;
    if (r >= 9.2233720368547758e18) return mk_int(INT64_MAX);
    if (r <= -9.2233720368547758e18) return mk_int(INT64_MIN);
    return mk_int((int64_t)r);
}

static Clove *prim_math_abs(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_DOUBLE) return mk_double(fabs(v->as.d));
    /* unsigned negate avoids UB on INT64_MIN (returns INT64_MIN, as Java does) */
    return mk_int(v->as.i < 0 ? (int64_t)(0u - (uint64_t)v->as.i) : v->as.i);
}

static Clove *prim_rand(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    double r = (double)rand() / ((double)RAND_MAX + 1.0);
    if (nargs > 0)
        return mk_double(r * as_num(argv[0]));
    return mk_double(r);
}

static Clove *prim_rand_int(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int64_t n = as_int(argv[0], "rand-int");
    if (n <= 0) return mk_int(0);
    return mk_int((int64_t)((double)rand() / ((double)RAND_MAX + 1.0) * (double)n));
}


/* ── bit operations (int64) ── */

#define BIT_FOLD(NAME, LABEL, OP) \
    static Clove *prim_##NAME(CloveEnv *env, Clove **argv, int nargs) { \
        (void)env; \
        int64_t v = as_int(argv[0], LABEL); \
        for (int bi_ = 1; bi_ < nargs; bi_++) v = v OP as_int(argv[bi_], LABEL); \
        return mk_int(v); \
    }

BIT_FOLD(bit_and, "bit-and", &)
BIT_FOLD(bit_or,  "bit-or",  |)
BIT_FOLD(bit_xor, "bit-xor", ^)

static Clove *prim_bit_not(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int(~as_int(argv[0], "bit-not"));
}

static Clove *prim_bit_and_not(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    int64_t v = as_int(argv[0], "bit-and-not");
    for (int bi_ = 1; bi_ < nargs; bi_++) v &= ~as_int(argv[bi_], "bit-and-not");
    return mk_int(v);
}

static Clove *prim_bsl(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int((int64_t)((uint64_t)as_int(argv[0], "bit-shift-left")
                            << (as_int(argv[1], "bit-shift-left") & 63)));
}

static Clove *prim_bsr(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int(as_int(argv[0], "bit-shift-right")
                  >> (as_int(argv[1], "bit-shift-right") & 63));
}

static Clove *prim_ubsr(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int((int64_t)((uint64_t)as_int(argv[0], "unsigned-bit-shift-right")
                            >> (as_int(argv[1], "unsigned-bit-shift-right") & 63)));
}

static Clove *prim_bit_test(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_bool((as_int(argv[0], "bit-test") >> (as_int(argv[1], "bit-test") & 63)) & 1);
}

static Clove *prim_bit_set(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int(as_int(argv[0], "bit-set") | ((int64_t)1 << (as_int(argv[1], "bit-set") & 63)));
}

static Clove *prim_bit_clear(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int(as_int(argv[0], "bit-clear") & ~((int64_t)1 << (as_int(argv[1], "bit-clear") & 63)));
}

static Clove *prim_bit_flip(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return mk_int(as_int(argv[0], "bit-flip") ^ ((int64_t)1 << (as_int(argv[1], "bit-flip") & 63)));
}

/* (char 97) → \a — code point to char. A char passes through; a 1-char
 * string is accepted leniently (its first byte). */
static Clove *prim_char(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_CHAR) return v;
    if (v != NIL && v->tag == CLOVE_STRING && v->as.str[0])
        return mk_char((unsigned char)v->as.str[0]);
    int64_t cp = as_int(v, "char");
    if (cp < 0 || cp > 0x10FFFF)   /* codepoints: astral chars are fine here, unlike the JVM's 16-bit char */
        clove_error_cls("IllegalArgumentException", "Value out of range for char: %lld", (long long)cp);
    return mk_char((int32_t)cp);
}

/* (str/replace-first s match repl) — first occurrence only. A #"..."/re-pattern
 * match does a single regex replacement ($1..$9 in repl); a string is literal. */
static Clove *prim_replace_first(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    if (str_is_regex(argv[1])) {
        char *s = as_str(argv[0], "str/replace-first");
        char *pat = as_str(argv[1], "str/replace-first");
        Clove *replv = argv[2];
        bool is_fn = replv != NIL && (replv->tag == CLOVE_FN || replv->tag == CLOVE_NATIVE);
        char *repl = is_fn ? NULL : as_str(argv[2], "str/replace-first");
        Rx *pool; int ngroups;
        Rx *prog = rx_compile(pat, &pool, &ngroups);
        rx_str_begin = s;
        SBuf out = {0};
        sb_grow(&out, 1); out.data[0] = '\0';
        const char *p = s;
        bool done = false;
        while (!done) {                            /* note: tests at the EOS NUL too */
            rx_reset_caps();
            rx_cap_s[0] = p;
            if (rx_m(prog, p)) {
                const char *mend = rx_match_end;
                rx_cap_e[0] = mend;
                if (is_fn) {
                    Clove *mv = rx_match_value(ngroups);
                    sb_puts(&out, as_str(apply(env, replv, &mv, 1), "replace fn"));
                    rx_str_begin = s;
                } else rx_subst(&out, repl);
                if (mend > p) p = mend;
                else if (*p) { sb_putc(&out, *p); p++; }  /* empty match mid-string */
                done = true;
            } else if (*p) { sb_putc(&out, *p); p++; }
            else done = true;                      /* end of string, no match */
        }
        sb_puts(&out, p);                          /* tail after the match */
        free(pool);
        Clove *res = mk_str(out.data, out.len);
        free(out.data);
        return res;
    }
    char *s = as_str(argv[0], "str/replace-first");
    char *m = as_str(argv[1], "str/replace-first");
    char *r = as_str(argv[2], "str/replace-first");
    char *hit = *m ? strstr(s, m) : NULL;
    if (!hit) return argv[0];
    SBuf sb = {0};
    sb_grow(&sb, 1);
    sb.data[0] = '\0';
    size_t pre = (size_t)(hit - s), ml = strlen(m), rl = strlen(r);
    sb_grow(&sb, pre + rl + strlen(hit + ml));
    memcpy(sb.data + sb.len, s, pre); sb.len += pre;
    memcpy(sb.data + sb.len, r, rl); sb.len += rl;
    strcpy(sb.data + sb.len, hit + ml); sb.len += strlen(hit + ml);
    Clove *out = mk_str(sb.data, sb.len);
    free(sb.data);
    return out;
}

/* ── read-string / eval / peek / pop / empty ── */

static Clove *prim_parse_long(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *s = as_str(argv[0], "parse-long");
    if (isspace((unsigned char)s[0])) return NIL;  /* no leading whitespace (Clojure) */
    char *end;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (end == s || *end != '\0') return NIL;  /* whole string or nil */
    if (errno == ERANGE) return NIL;           /* overflow: nil, like Clojure */
    return mk_int((int64_t)v);
}

/* Java's Double.parseDouble, which parse-double wraps: surrounding
 * whitespace is trimmed; NaN, Infinity, hex floats (0x1p3) and an f/d
 * suffix are accepted; C-only spellings (inf, nan, 0x10) are not. */
static Clove *prim_parse_double(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    char *s = as_str(argv[0], "parse-double");
    const char *b = s, *e = s + strlen(s);
    while (b < e && (unsigned char)*b <= ' ') b++;
    while (e > b && (unsigned char)e[-1] <= ' ') e--;
    const char *q = b;
    bool neg = false;
    if (q < e && (*q == '+' || *q == '-')) neg = *q++ == '-';
    size_t rest = (size_t)(e - q);
    if (rest == 3 && !memcmp(q, "NaN", 3)) return mk_double(NAN);
    if (rest == 8 && !memcmp(q, "Infinity", 8)) return mk_double(neg ? -INFINITY : INFINITY);
    if (rest > 0 && strchr("fFdD", e[-1])) e--;
    bool ok = false;
    if (e - q > 2 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
        const char *t = q + 2; int nd = 0;
        while (t < e && isxdigit((unsigned char)*t)) { t++; nd++; }
        if (t < e && *t == '.') { t++; while (t < e && isxdigit((unsigned char)*t)) { t++; nd++; } }
        if (nd && t < e && (*t == 'p' || *t == 'P')) {
            t++;
            if (t < e && (*t == '+' || *t == '-')) t++;
            const char *d0 = t;
            while (t < e && isdigit((unsigned char)*t)) t++;
            ok = t > d0 && t == e;
        }
    } else {
        const char *t = q; int nd = 0;
        while (t < e && isdigit((unsigned char)*t)) { t++; nd++; }
        if (t < e && *t == '.') { t++; while (t < e && isdigit((unsigned char)*t)) { t++; nd++; } }
        if (nd && t < e && (*t == 'e' || *t == 'E')) {
            t++;
            if (t < e && (*t == '+' || *t == '-')) t++;
            const char *d0 = t;
            while (t < e && isdigit((unsigned char)*t)) t++;
            if (t == d0) nd = 0;
        }
        ok = nd && t == e;
    }
    if (!ok) return NIL;
    char sbuf[64];
    size_t n = (size_t)(e - b);
    char *buf = n < sizeof sbuf ? sbuf : xmalloc(n + 1);
    memcpy(buf, b, n); buf[n] = '\0';
    double v = strtod(buf, NULL);
    if (buf != sbuf) free(buf);
    return mk_double(v);
}

/* (read-string s) or (read-string opts s); of opts only :eof is used
 * (reader conditionals are always allowed). */
static Clove *prim_read_string(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *opts = nargs > 1 ? argv[0] : NIL;
    const char *p = as_str(argv[nargs > 1 ? 1 : 0], "read-string");
    /* Nested reads (load-file, require shims) must not disturb the host
     * file's line tracking — else later top-level forms inherit bogus
     * line meta and error carets point at the wrong line. */
    int save_line = rd_line;
    const char *save_start = rd_line_start;
    Clove *save_file = rd_file_cell;
    rd_line = 1;
    rd_line_start = p;
    rd_file_cell = NULL;
    rd_suppress_tags = 0;
    Clove *form = read_form(&p);
    rd_line = save_line;
    rd_line_start = save_start;
    rd_file_cell = save_file;
    Clove *eof;
    if (!form && opts != NIL && opts->tag == CLOVE_MAP && map_find(opts, mk_kw(intern("eof", 3)), &eof))
        return eof;
    return form ? form : NIL;
}

/* Whether id names an IANA zone in the system database. libc reads an unknown
 * TZ as UTC, so the file is checked first. */
static bool tz_known(const char *id) {
    if (!isalpha((unsigned char)id[0]) || strstr(id, "..")) return false;
    const char *dirs[] = { getenv("TZDIR"), "/usr/share/zoneinfo", "/usr/lib/zoneinfo" };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        char path[1024], magic[4];
        if (!dirs[i]) continue;
        int n = snprintf(path, sizeof path, "%s/%s", dirs[i], id);
        if (n < 0 || (size_t)n >= sizeof path) continue;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        bool ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "TZif", 4);
        fclose(f);
        if (ok) return true;
    }
    return false;
}

/* (clove/system-tz*) → the IANA id of the local zone, or nil when it has none. */
static Clove *prim_system_tz(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs;
    const char *id = getenv("TZ");
    if (id) {
        if (*id == ':') id++;
        return tz_known(id) ? mk_str(id, strlen(id)) : NIL;
    }
#ifndef _WIN32
    char link[1024];
    ssize_t n = readlink("/etc/localtime", link, sizeof link - 1);
    if (n > 0) {
        link[n] = 0;
        char *z = strstr(link, "zoneinfo/");
        if (z && tz_known(z + 9)) return mk_str(z + 9, strlen(z + 9));
    }
#endif
    return NIL;
}

/* (clove/tz-offset-ms* epoch-ms) → the local zone's UTC offset at that instant
 * (LocalDate/now, LocalDateTime/now read the system zone, as the JVM does).
 * (clove/tz-offset-ms* epoch-ms id) → the same for an IANA zone, nil if unknown.
 * shortcut: swaps TZ process-wide, parse TZif if a threaded embedder needs it. */
static Clove *prim_tz_offset(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    time_t t = nargs > 0 && argv[0] != NIL ? (time_t)(as_int(argv[0], "tz-offset") / 1000) : time(NULL);
    struct tm lt, gt;
    if (nargs > 1 && argv[1] != NIL) {
        const char *id = as_str(argv[1], "tz-offset");
#ifdef _WIN32
        (void)id;
        return NIL;
#else
        if (!tz_known(id)) return NIL;
        const char *cur = getenv("TZ");
        char *saved = cur ? strdup(cur) : NULL;
        setenv("TZ", id, 1);
        tzset();
        localtime_r(&t, &lt);
        if (saved) setenv("TZ", saved, 1); else unsetenv("TZ");
        tzset();
        free(saved);
        gmtime_r(&t, &gt);
#endif
    } else {
#ifdef _WIN32
    localtime_s(&lt, &t); gmtime_s(&gt, &t);
#else
    localtime_r(&t, &lt); gmtime_r(&t, &gt);
#endif
    }
    int64_t days = lt.tm_year == gt.tm_year ? lt.tm_yday - gt.tm_yday : lt.tm_year > gt.tm_year ? 1 : -1;
    int64_t secs = (days * 24 + (lt.tm_hour - gt.tm_hour)) * 3600 + (lt.tm_min - gt.tm_min) * 60 + (lt.tm_sec - gt.tm_sec);
    return mk_int(secs * 1000);
}

/* (clove/read-one* s) → [form rest-of-s], or nil when s holds no more forms:
 * one read from a stream's buffered text (read, read+string). */
static Clove *prim_read_one(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)nargs;
    const char *p0 = as_str(argv[0], "read"), *p = p0;
    int save_line = rd_line;
    const char *save_start = rd_line_start;
    Clove *save_file = rd_file_cell;
    rd_line = 1; rd_line_start = p; rd_file_cell = NULL; rd_suppress_tags = 0;
    skip_ws(&p);
    Clove *form = *p ? read_form(&p) : NULL;
    rd_line = save_line; rd_line_start = save_start; rd_file_cell = save_file;
    if (!form) return NIL;
    Clove *items[2] = { form, mk_str(p, strlen(p)) };
    return mk_vector(items, 2);
}

static Clove *prim_eval(CloveEnv *env, Clove **argv, int nargs) {
    /* Like Clojure: evaluates with no access to local lexical scope. */
    return eval(env_root(env), argv[0]);
}

static Clove *prim_peek(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v == NIL) return NIL;
    if (v->tag == CLOVE_LIST) return v->as.cons.head;          /* list: first */
    if (v->tag == CLOVE_VECTOR)                                 /* vector: last */
        return vec_len(v) ? vec_nth(v, vec_len(v) - 1) : NIL;
    clove_error("peek: %s is not a list or vector", val_desc(v));
    return NIL;
}

static Clove *prim_pop(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    Clove *v = argv[0];
    if (v != NIL && v->tag == CLOVE_LIST) return v->as.cons.tail;
    if (v != NIL && v->tag == CLOVE_VECTOR) {
        uint32_t cnt = v->as.vec.count;
        if (cnt == 0) clove_error_cls("IllegalStateException", "Can't pop empty vector");
        if (v->as.vec.bcount)       /* a slice: one shorter */
            return vec_with_meta(vec_slice(v, 0, cnt - 1), v->meta);
        if (v->as.vec.taillen > 1)  /* fast path: shrink the tail */
            return vec_cell(v->as.vec.root, v->as.vec.shift, cnt - 1,
                            v->as.vec.tail, (uint8_t)(v->as.vec.taillen - 1), NULL);
        /* the tail would empty: pop! takes the trie's last leaf as the new one */
        Clove *t = prim_transient(env, &v, 1);
        return prim_persistent_bang(env, (Clove *[]){ prim_pop_bang(env, &t, 1) }, 1);
    }
    if (v == NIL) return NIL;                       /* (pop nil) is nil */
    if (v->tag == CLOVE_EMPTY) clove_error_cls("IllegalStateException", "Can't pop empty list");
    clove_error_cls("ClassCastException", "pop: %s is not a list or vector", val_desc(v));
    return NIL;
}

static Clove *prim_empty(CloveEnv *env, Clove **argv, int nargs) {
    Clove *v = argv[0];
    if (v == NIL) return NIL;
    switch (v->tag) {
        case CLOVE_LIST: case CLOVE_LAZY: case CLOVE_EMPTY: return EMPTY;  /* (empty '(1 2)) => () */
        case CLOVE_VECTOR: return mk_empty_vec();
        case CLOVE_MAP: {
            Clove *out;
            if (dispatch_deftype_method(env, v, "empty", NULL, 0, &out)) return out;
            return mk_map();
        }
        case CLOVE_SET:    return mk_set();
        case CLOVE_SORTED: return mk_sorted(v->as.sorted.cmp, v->as.sorted.is_map);
        default:          return NIL;
    }
}

/* ── coroutine engine (Lua-style: new / resume / yield / status) ──
 * The save/restore dance: a SWITCH-IN (resume) installs the target's vstack
 * segment + scalar state then swapcontexts; a SWITCH-OUT (yield / die) stashes
 * the leaving coro's segment, installs the resumer's state, then swapcontexts.
 * So each direction restores exactly the context it jumps to. */
#ifdef CLOVE_HAVE_CORO
#if defined(__APPLE__) && defined(__clang__)
/* Darwin marks the ucontext family deprecated (since 10.6) yet still ships
 * and supports it; it is this engine's substrate, used deliberately. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
#define CORO_STACK_SIZE (1u << 20)   /* 1 MiB C stack per coro (eval recurses) */
#define CORO_VSTACK_CAP (1u << 14)   /* 16K operand slots per coro (128 KiB) */

/* Save the active execution state (the globals) into a coro's slot, or main's.
 * The vstack trio is part of this: switching coros swaps the whole value stack
 * so each coro keeps its own stable array (absolute argv pointers stay valid). */
static void state_save(Coro *c) {
    if (c) { c->s_err_top = err_top; c->s_cur_exc = cur_exc; c->s_eval_sp = eval_sp;
             c->s_vm_tsp = vm_tsp;
             c->s_vstack = vstack; c->s_vsp = vsp; c->s_vstack_cap = vstack_cap; }
    else   { main_s_err_top = err_top; main_s_cur_exc = cur_exc; main_s_eval_sp = eval_sp;
             main_s_vm_tsp = vm_tsp;
             main_s_vstack = vstack; main_s_vsp = vsp; main_s_vstack_cap = vstack_cap; }
}
static void state_load(Coro *c) {
    if (c) { err_top = c->s_err_top; cur_exc = c->s_cur_exc; eval_sp = c->s_eval_sp;
             vm_tsp = c->s_vm_tsp;
             vstack = c->s_vstack; vsp = c->s_vsp; vstack_cap = c->s_vstack_cap; }
    else   { err_top = main_s_err_top; cur_exc = main_s_cur_exc; eval_sp = main_s_eval_sp;
             vm_tsp = main_s_vm_tsp;
             vstack = main_s_vstack; vsp = main_s_vsp; vstack_cap = main_s_vstack_cap; }
}

/* Switch INTO target, passing val. Runs on the resumer's context. */
static Clove *coro_resume(Coro *target, Clove *val) {
    Coro *resumer = coro_current;
    char anchor;
    if (resumer) resumer->saved_sp = &anchor; else coro_main_saved_sp = &anchor;
    state_save(resumer);                 /* stash resumer's globals (incl. its vstack) */
    if (resumer) resumer->status = CORO_NORMAL;
    target->resumer = resumer;
    target->xfer = val;
    coro_current = target; target->status = CORO_RUNNING;
    state_load(target);                  /* install target's vstack + scalars */
    target->s_dyn = dyn_enter(target->s_dyn);
    swapcontext(resumer ? &resumer->ctx : &coro_main_ctx, &target->ctx);
    /* ← target yielded or died back to us; it already restored our state. */
    if (target->status == CORO_DEAD) coro_free_stacks(target);
    return target->xfer;
}

/* Switch OUT to the resumer with the given exit status (SUSPENDED or DEAD). */
static void coro_switch_out(Coro *self, CoroStatus st, void *sp) {
    self->s_dyn = dyn_leave(self->s_dyn);
    self->saved_sp = sp;
    state_save(self);                    /* keep self's vstack as-is for resume */
    self->status = st;
    Coro *resumer = self->resumer;
    coro_current = resumer;
    if (resumer) resumer->status = CORO_RUNNING;
    state_load(resumer);
}

static Clove *coro_yield(Clove *val) {
    Coro *self = coro_current;
    if (!self) clove_error("coro/yield outside a coroutine");
    char anchor;
    self->xfer = val;
    coro_switch_out(self, CORO_SUSPENDED, &anchor);
    swapcontext(&self->ctx, self->resumer ? &self->resumer->ctx : &coro_main_ctx);
    /* ← resumed again; coro_resume restored our vstack + state. */
    return self->xfer;
}

static void coro_trampoline(void) {
    Coro *self = coro_current;
    ErrFrame base; base.prev = NULL; base.vsp_save = vsp; base.esp_save = eval_sp;
    base.vm_tsp_save = vm_tsp; base.ns_save = cur_reader_ns; base.nsvar_save = g_ns_binding ? g_ns_binding->value : NULL;
    base.rd_line_save = rd_line; base.rd_start_save = rd_line_start;
    base.rd_file_save = rd_file_cell;
    err_top = &base;
    if (setjmp(base.jb) == 0) {
        self->xfer = apply(gc_root_envs[0], self->thunk, NULL, 0);
        self->error = NULL;
    } else {
        vsp = base.vsp_save; eval_sp = base.esp_save; vm_tsp = base.vm_tsp_save; cur_reader_ns = base.ns_save; if (g_ns_binding && base.nsvar_save) g_ns_binding->value = base.nsvar_save;
        rd_line = base.rd_line_save; rd_line_start = base.rd_start_save;
        rd_file_cell = base.rd_file_save;
        self->error = err_as_value();
        self->xfer = self->error;
    }
    coro_switch_out(self, CORO_DEAD, NULL);
    setcontext(self->resumer ? &self->resumer->ctx : &coro_main_ctx);
    /* unreachable */
}

/* The stack is mmap'd with a PROT_NONE page below it, so recursion that
 * gets past clove_check_stack faults instead of overwriting the heap. If the
 * mapping fails (e.g. vm.max_map_count), fall back to malloc, unguarded. */
#define CORO_STACK_CACHE 16          /* recently freed mappings kept for reuse */
static char *coro_stack_cache[CORO_STACK_CACHE];
static int coro_stack_ncached;

static void coro_stack_alloc(Coro *co) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (coro_stack_ncached) {           /* skip the mmap/mprotect/munmap round */
        co->stack_map = coro_stack_cache[--coro_stack_ncached];
        co->stack = co->stack_map + page;
        return;
    }
    char *base = mmap(NULL, CORO_STACK_SIZE + page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base != MAP_FAILED) {
        if (mprotect(base, page, PROT_NONE) == 0) {
            co->stack_map = base;
            co->stack = base + page;
            return;
        }
        munmap(base, CORO_STACK_SIZE + page);
    }
    co->stack_map = NULL;
    co->stack = xmalloc(CORO_STACK_SIZE);
}

/* Release a coro's stacks. Only ever called when it is not running: from
 * coro_resume once it has died (we are back on the resumer's stack), or
 * from the sweep. */
static void coro_free_stacks(Coro *co) {
    if (co->stack_map && coro_stack_ncached < CORO_STACK_CACHE)
        coro_stack_cache[coro_stack_ncached++] = co->stack_map;
    else if (co->stack_map)
        munmap(co->stack_map, CORO_STACK_SIZE + (size_t)(co->stack - co->stack_map));
    else
        free(co->stack);
    free(co->s_vstack);
    co->stack = co->stack_map = co->stack_top = NULL;
    co->s_vstack = NULL;
    co->s_vsp = 0;
}

static Clove *coro_new(Clove *thunk) {
    Clove *cell = alloc(CLOVE_CORO);     /* as.coro zeroed → GC-safe before attach */
    Coro *co = xmalloc(sizeof(Coro));
    memset(co, 0, sizeof *co);
    co->self = cell; co->thunk = thunk; co->xfer = NIL; co->error = NULL;
    co->s_cur_exc = NIL; co->status = CORO_NEW;
    co->s_vstack = xmalloc(sizeof(Clove *) * CORO_VSTACK_CAP);   /* this coro's own vstack */
    co->s_vsp = 0;
    co->s_vstack_cap = CORO_VSTACK_CAP;
    coro_stack_alloc(co);
    /* the stacks live outside the cell pools: count them toward GC pressure.
     * Only the pages a coro touches are resident (tens of KiB, not the 1 MiB
     * reserved), and a dead coro frees its stacks at once, so count 64 KiB:
     * the full size made 50k live futures collect every ~230 spawns. */
    gc_extra_bytes += 64u * 1024;
    co->stack_size = CORO_STACK_SIZE;
    co->stack_top = co->stack + CORO_STACK_SIZE;
    getcontext(&co->ctx);
    co->ctx.uc_stack.ss_sp = co->stack;
    co->ctx.uc_stack.ss_size = CORO_STACK_SIZE;
    co->ctx.uc_link = NULL;
    makecontext(&co->ctx, coro_trampoline, 0);
    cell->as.coro = co;
    return cell;
}

static Clove *prim_coro_new(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 1) clove_error("coro/new: needs a thunk");
    Clove *f = argv[0];
    if (!(f->tag == CLOVE_FN || f->tag == CLOVE_NATIVE))
        clove_error("coro/new: argument must be a function");
    return coro_new(f);
}
static Clove *prim_coro_resume(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 1 || argv[0]->tag != CLOVE_CORO) clove_error("coro/resume: not a coroutine");
    Coro *co = argv[0]->as.coro;
    if (co->status == CORO_DEAD) clove_error("coro/resume: coroutine is dead");
    if (co->status == CORO_RUNNING || co->status == CORO_NORMAL)
        clove_error("coro/resume: coroutine is already running");
    Clove *r = coro_resume(co, nargs > 1 ? argv[1] : NIL);
    if (co->status == CORO_DEAD && co->error) clove_throw_value(co->error);  /* propagate */
    return r;
}
static Clove *prim_coro_yield(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    return coro_yield(nargs > 0 ? argv[0] : NIL);
}
static Clove *prim_coro_status(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 1 || argv[0]->tag != CLOVE_CORO) clove_error("coro/status: not a coroutine");
    const char *s;
    switch (argv[0]->as.coro->status) {
        case CORO_NEW: s = "new"; break;
        case CORO_SUSPENDED: s = "suspended"; break;
        case CORO_RUNNING: s = "running"; break;
        case CORO_NORMAL: s = "normal"; break;
        default: s = "dead"; break;
    }
    return mk_kw(intern(s, strlen(s)));
}
static Clove *prim_coro_alive(CloveEnv *env, Clove **argv, int nargs) {
    (void)env;
    if (nargs < 1 || argv[0]->tag != CLOVE_CORO) clove_error("coro/alive?: not a coroutine");
    return argv[0]->as.coro->status == CORO_DEAD ? FALSE : TRUE;
}
#if defined(__APPLE__) && defined(__clang__)
#pragma clang diagnostic pop
#endif
#else  /* no coroutine support (e.g. Windows) */
static Clove *prim_coro_new(CloveEnv *env, Clove **argv, int nargs) {
    (void)env; (void)argv; (void)nargs; clove_error("coroutines unavailable on this platform");
}
static Clove *prim_coro_resume(CloveEnv *env, Clove **argv, int nargs) { return prim_coro_new(env, argv, nargs); }
static Clove *prim_coro_yield(CloveEnv *env, Clove **argv, int nargs) { return prim_coro_new(env, argv, nargs); }
static Clove *prim_coro_status(CloveEnv *env, Clove **argv, int nargs) { return prim_coro_new(env, argv, nargs); }
static Clove *prim_coro_alive(CloveEnv *env, Clove **argv, int nargs) { return prim_coro_new(env, argv, nargs); }
#endif  /* CLOVE_HAVE_CORO */

/* ───── Public C API ─────────────────────────────────────────────────── */

CloveEnv *clove_new_env(void);
Clove    *clove_eval_string(CloveEnv *env, const char *src);
void     clove_print(Clove *v);
void     clove_define_native(CloveEnv *env, const char *name, CloveNativeFn fn);
void     clove_set_stack_base(void *p);
void     clove_set_embedded_files(const CloveEmbeddedFile *files, int n);

void clove_define_native(CloveEnv *env, const char *name, CloveNativeFn fn) {
    env_define_root(env_root(env), intern(name, strlen(name)), mk_native(fn));
}

/* Register bundled .clj dependencies so slurp/require/load-file find them
 * without a filesystem. Call before clove_eval_string. */
void clove_set_embedded_files(const CloveEmbeddedFile *files, int n) {
    clove_embedded = files; clove_n_embedded = n;
}

/* Record the high-water mark of the C stack for conservative root scanning.
 * Call with the address of a local near the top of the thread (e.g. &argc in
 * main) before evaluating anything. Safe to call repeatedly — keeps the
 * highest address seen (downward-growing stacks). */
void clove_set_stack_base(void *p) {
    if (!gc_stack_base || p > gc_stack_base) {
        gc_stack_base = p;
        stack_floor_init((const char *)p);   /* recompute the C-stack overflow floor */
    }
}

/* ───── Prelude (Clojure source: core fns and macros) ─────────────────── */

/* Core functions and macros written in clove itself. Evaluated once at env
 * creation — every line here is one we don't maintain as a C primitive. */
static const char *PRELUDE =
    "(defn identity [x] x)\n"
    "(defn some? [x] (not (nil? x)))\n"
    "(defn not= [& args] (not (apply = args)))\n"
    "(defn even? [n] (zero? (mod n 2)))\n"
    "(defn odd? [n] (not (even? n)))\n"
    /* (abs Long/MIN_VALUE) is Long/MIN_VALUE (Math.abs), not an overflow */
    "(defn abs [x] (if (neg? x) (if (int? x) (unchecked-subtract x) (- x)) x))\n"
    /* a NaN argument wins, as in Numbers.max/min */
    "(defn max [x & xs] (reduce (fn [a b] (cond (> a b) a (< a b) b (and (double? a) (clove/nan?* a)) a :else b)) x xs))\n"
    "(defn min [x & xs] (reduce (fn [a b] (cond (< a b) a (> a b) b (and (double? a) (clove/nan?* a)) a :else b)) x xs))\n"
    "(defn complement [f] (fn [& args] (not (apply f args))))\n"
    "(defn constantly [x] (fn [& args] x))\n"
    "(defn comp\n"
    "  ([] identity)\n"
    "  ([f] f)\n"
    "  ([f g] (fn ([] (f (g))) ([x] (f (g x))) ([x y] (f (g x y))) ([x y & args] (f (apply g x y args)))))\n"
    "  ([f g & fs] (reduce comp (comp f g) fs)))\n"
    "(defn partial\n"
    "  ([f] f)\n"
    "  ([f a] (fn ([] (f a)) ([x] (f a x)) ([x y] (f a x y)) ([x y & args] (apply f a x y args))))\n"
    "  ([f a b] (fn ([] (f a b)) ([x] (f a b x)) ([x y] (f a b x y)) ([x y & args] (apply f a b x y args))))\n"
    "  ([f a b & more] (fn [& args] (apply f a b (concat more args)))))\n"
    /* reduce over `from` itself, not (seq from): a reify IReduce reduces itself */
    "(defn into [to from]\n"
    "  (cond (and (meta to) (clove/queue? to)) (reduce conj to from)\n"   /* a transient would flatten it */
    "        (vector? to) (persistent! (reduce conj! (transient to) from))\n"
    "        (clove/editable? to)\n"
    "        (let [r (persistent! (reduce conj! (transient to) from)) mt (meta to)]\n"
    "          (if mt (with-meta r mt) r))\n"
    "        :else (reduce conj to from)))\n"
    "(defn mapv\n"
    "  ([f coll] (apply vector (map f coll)))\n"
    "  ([f c1 c2] (apply vector (map f c1 c2)))\n"
    "  ([f c1 c2 & more] (apply vector (apply map f c1 c2 more))))\n"
    "(defn filterv [f coll] (apply vector (filter f coll)))\n"
    "(defn repeat [n x] (map (constantly x) (range n)))\n"
    "(defn nthrest [coll n] (drop n coll))\n"
    "(defn split-at [n coll] [(take n coll) (drop n coll)])\n"
    "(defn str/split-lines [s] (re-split s \"\\r?\\n\"))\n"
    "(defmacro if-not [test then & else] `(if (not ~test) ~then ~@else))\n"
    "(defmacro fn* [& body] (cons 'fn body))\n"   /* fn* === fn (clove fn is the special form) */
    /* (. target member ..) interop: (. Class (m a)) -> (Class/m a) when target is
       a class (dotted or Capitalized), else instance (.m target a). */
    "(defmacro . [target member & args]\n"
    "  (let [m (if (seq? member) member (cons member args))\n"
    "        s (str target)\n"
    "        c (when (pos? (count s)) (int (first s)))\n"
    "        static? (and (symbol? target) (or (str/includes? s \".\") (and c (>= c 65) (<= c 90))))]\n"
    "    (if static?\n"
    "      (cons (symbol (str s \"/\" (first m))) (rest m))\n"
    "      (cons (symbol (str \".\" (first m))) (cons target (rest m))))))\n"
    /* (.. x a (b c) ..) threads interop: (.. x a b) => (. (. x a) b) */
    "(defmacro .. [x & forms] (reduce (fn [acc f] (list '. acc f)) x forms))\n"
    "(defn .getClass [x] (type x))\n"
    "(defn .isInstance [k o] (isa? (type o) k))\n"
    "(defmacro let* [& body] (cons 'let body))\n"
    "(defmacro loop* [& body] (cons 'loop body))\n"
    "(defmacro when-not [test & body] `(if ~test nil (do ~@body)))\n"
    /* locking: clove is single-threaded, so it just runs the body */
    "(defmacro locking [_ & body] `(do ~@body))\n"
    "(defmacro -> [x & forms]\n"
    "  (loop [x x forms forms]\n"
    "    (if (empty? forms)\n"
    "      x\n"
    "      (let [form (first forms)\n"
    "            threaded (if (list? form)\n"
    "                       (cons (first form) (cons x (rest form)))\n"
    "                       (list form x))]\n"
    "        (recur threaded (rest forms))))))\n"
    "(defmacro ->> [x & forms]\n"
    "  (loop [x x forms forms]\n"
    "    (if (empty? forms)\n"
    "      x\n"
    "      (let [form (first forms)\n"
    "            threaded (if (list? form)\n"
    "                       (concat form (list x))\n"
    "                       (list form x))]\n"
    "        (recur threaded (rest forms))))))\n"
    /* seq utilities */
    "(defn mapcat [f coll] (apply concat (map f coll)))\n"
    "(defn remove [pred coll] (filter (complement pred) coll))\n"
    "(defn keep [f coll] (filter some? (map f coll)))\n"
    "(defn butlast [coll]\n"
    "  (loop [ret [] s (seq coll)] (if (next s) (recur (conj ret (first s)) (next s)) (seq ret))))\n"
    "(defn every? [pred coll]\n"
    "  (loop [s (seq coll)]\n"
    "    (cond (nil? s) true\n"
    "          (pred (first s)) (recur (next s))\n"
    "          :else false)))\n"
    "(defn some [pred coll]\n"
    "  (loop [s (seq coll)]\n"
    "    (if s\n"
    "      (let [r (pred (first s))]\n"
    "        (if r r (recur (next s))))\n"
    "      nil)))\n"
    "(defn take-while [pred coll]\n"
    "  (loop [s (seq coll) acc (list)]\n"
    "    (if (and s (pred (first s)))\n"
    "      (recur (next s) (cons (first s) acc))\n"
    "      (reverse acc))))\n"
    "(defn drop-while [pred coll]\n"
    "  (lazy-seq (loop [s (seq coll)]\n"
    "              (if (and s (pred (first s))) (recur (next s)) s))))\n"
    "(defn interpose [sep coll] (rest (mapcat (fn [x] (list sep x)) coll)))\n"
    "(defn partition\n"
    "  ([n coll] (partition n n coll))\n"
    "  ([n step coll]\n"
    "   (lazy-seq (let [s (seq coll) p (take n s)]\n"
    "               (if (and s (= n (count p)))\n"
    "                 (cons p (partition n step (drop step s)))))))\n"
    "  ([n step pad coll]\n"          /* pad the final short partition (Clojure's 4-arity) */
    "   (lazy-seq (let [s (seq coll) p (take n s)]\n"
    "               (if s\n"
    "                 (if (= n (count p))\n"
    "                   (cons p (partition n step pad (drop step s)))\n"
    "                   (list (take n (concat p pad)))))))))\n"
    "(defn distinct\n"
    "  ([] (distinct-xf))\n"
    "  ([coll]\n"
    "   (let [step (fn step [s seen]\n"
    "                (lazy-seq\n"
    "                  (loop [s (seq s)]\n"
    "                    (when s\n"
    "                      (let [x (first s)]\n"
    "                        (if (contains? seen x)\n"
    "                          (recur (next s))\n"
    "                          (cons x (step (rest s) (conj seen x)))))))))]\n"
    "     (step coll #{}))))\n"
    /* group-by and frequencies are natives; these serve deftypes and records */
    "(defn clove/group-by-reduce [f coll]\n"
    "  (persistent!\n"
    "    (reduce (fn [m x] (let [k (f x)] (assoc! m k (conj (get m k []) x)))) (transient {}) coll)))\n"
    "(defn clove/frequencies-reduce [coll]\n"
    "  (persistent! (reduce (fn [m x] (assoc! m x (inc (get m x 0)))) (transient {}) coll)))\n"
    "(defn juxt\n"
    "  ([f] (fn [& args] [(apply f args)]))\n"
    "  ([f g] (fn ([x] [(f x) (g x)]) ([& args] [(apply f args) (apply g args)])))\n"
    "  ([f g & more]\n"
    "   (let [fs (apply vector f g more)]\n"
    "     (fn ([x] (mapv (fn [f] (f x)) fs)) ([& args] (mapv (fn [f] (apply f args)) fs))))))\n"
    "(defn sort-by\n"
    "  ([f coll] (sort (fn [a b] (< (compare (f a) (f b)) 0)) coll))\n"
    /* comparator arity: cmp may be a boolean pred (>) or 3-way (compare) */
    "  ([f cmp coll]\n"
    "   (sort (fn [a b] (let [r (cmp (f a) (f b))]\n"
    "                     (if (number? r) (neg? r) r))) coll)))\n"
    /* associative utilities */
    "(defn select-keys [m ks]\n"
    "  (reduce (fn [acc k] (if (contains? m k) (assoc acc k (get m k)) acc)) {} ks))\n"
    /* string helpers */
    "(defn str/join\n"
    "  ([coll] (apply str coll))\n"
    "  ([sep coll] (apply str (interpose sep coll))))\n"
    /* control-flow macros */
    "(defmacro if-let [bindings then & else]\n"
    "  `(let [t# ~(nth bindings 1)]\n"
    "     (if t# (let [~(nth bindings 0) t#] ~then) ~@else)))\n"
    "(defmacro when-let [bindings & body]\n"
    "  `(let [t# ~(nth bindings 1)]\n"
    "     (when t# (let [~(nth bindings 0) t#] ~@body))))\n"
    "(defmacro when-first [bindings & body]\n"   /* (when-first [x coll] ..) */
    "  `(when-let [xs# (seq ~(nth bindings 1))]\n"
    "     (let [~(nth bindings 0) (first xs#)] ~@body)))\n"
    "(defmacro dotimes [bindings & body]\n"
    "  `(loop [~(nth bindings 0) 0]\n"
    "     (when (< ~(nth bindings 0) ~(nth bindings 1))\n"
    "       ~@body\n"
    "       (recur (inc ~(nth bindings 0))))))\n"
    /* multi-binding doseq nests: (doseq [a as b bs] ...) iterates b per a */
    /* doseq supports the same binding modifiers as for (:let/:when/:while) */
    /* a binding's modifiers up to its last :while, when that is not simply the
       first: expands to `inner`, or () where a :when fails, or ::stop where a
       :while does (for and doseq end the binding's seq on it) */
    "(defn clove/late-while [more]\n"
    "  (loop [i 0 end nil]\n"
    "    (if (and (< i (count more)) (keyword? (nth more i)))\n"
    "      (recur (+ i 2) (if (= :while (nth more i)) (+ i 2) end))\n"
    "      (if (and end (> end 2)) end nil))))\n"
    "(defn clove/mods-expand [mods inner]\n"
    "  (if (empty? mods)\n"
    "    inner\n"
    "    (let [k (nth mods 0) v (nth mods 1) r (clove/mods-expand (drop 2 mods) inner)]\n"
    "      (cond (= k :let)  `(let ~v ~r)\n"
    "            (= k :when) `(if ~v ~r (list))\n"
    "            :else       `(if ~v ~r :clove/stop)))))\n"
    "(defmacro doseq [bindings & body]\n"
    "  (if (empty? bindings)\n"
    "    `(do ~@body nil)\n"
    "    (let [k (nth bindings 0) v (nth bindings 1) more (vec (drop 2 bindings))\n"
    "          [v more] (if (and (= (first more) :while) (not (clove/late-while more)))\n"
    "                     [`(take-while (fn [~k] ~(second more)) ~v) (vec (drop 2 more))]\n"
    "                     [v more])]\n"
    "      (cond\n"
    "        (= k :when) `(if ~v (doseq ~more ~@body) nil)\n"
    "        (= k :let)  `(let ~v (doseq ~more ~@body))\n"
    "        (clove/late-while more)\n"
    "        (let [n (clove/late-while more)]\n"
    "          `(loop [s# (seq ~v)]\n"
    "             (when s#\n"
    "               (when-not (identical? :clove/stop\n"
    "                           (let [~k (first s#)]\n"
    "                             ~(clove/mods-expand (take n more) `(doseq ~(vec (drop n more)) ~@body))))\n"
    "                 (recur (next s#))))))\n"
    "        :else `(loop [s# (seq ~v)]\n"
    "                 (when s#\n"
    "                   (let [~k (first s#)] (doseq ~more ~@body))\n"
    "                   (recur (next s#))))))))\n"
    "(defmacro while [test & body]\n"
    "  `(loop [] (when ~test ~@body (recur))))\n"
    /* case: a (v1 v2 ...) test matches any member (Clojure semantics);
     * no match and no default throws No matching clause. */
    "(defmacro case [e & clauses]\n"
    "  (let [g (gensym \"case\")\n"
    "        pred (fn [t]\n"
    "               (if (and (seq? t) (seq t))\n"   /* a LIST/seq clause key (incl. a lazy seq from a macro) is multi-constant; a vector is a single constant */
    "                 (cons 'or (map (fn [v] (list '= g (list 'quote v))) t))\n"
    "                 (list '= g (list 'quote t))))]\n"
    "    (list 'let [g e]\n"
    "      (cons 'cond\n"
    "        (loop [cs clauses acc (list)]\n"
    "          (if (empty? cs)\n"
    "            (reverse (cons (list 'throw (list 'IllegalArgumentException.\n"
    "                                             (list 'str \"No matching clause: \" (list 'pr-str g))))\n"
    "                           (cons :else acc)))\n"
    "            (if (empty? (rest cs))\n"
    "              (reverse (cons (first cs) (cons :else acc)))\n"
    "              (recur (rest (rest cs))\n"
    "                     (cons (first (rest cs))\n"
    "                           (cons (pred (first cs)) acc))))))))))\n"
    "(defmacro for [bindings body]\n"
    "  (if (empty? bindings)\n"
    "    `(list ~body)\n"
    "    (let [k (nth bindings 0) v (nth bindings 1) more (vec (drop 2 bindings))\n"
    /* [x xs :while p ...] — truncate THIS binding's seq: p sees x (+ outers) */
    "          [v more] (if (and (= (first more) :while) (not (clove/late-while more)))\n"
    "                     [`(take-while (fn [~k] ~(second more)) ~v) (vec (drop 2 more))]\n"
    "                     [v more])]\n"
    "      (cond\n"
    "        (= k :when) `(if ~v (for ~more ~body) (list))\n"
    "        (= k :let)  `(let ~v (for ~more ~body))\n"
    "        (clove/late-while more)\n"
    "        (let [n (clove/late-while more)]\n"
    "          `(mapcat identity\n"
    "             (take-while (fn [s#] (not (identical? :clove/stop s#)))\n"
    "               (map (fn [~k] ~(clove/mods-expand (take n more) `(for ~(vec (drop n more)) ~body))) ~v))))\n"
    /* innermost simple binding: (mapcat (fn [k] (list body)) v) == (map ..) but
       without the per-element concat lazy-thunk churn */
    "        (empty? more) `(map (fn [~k] ~body) ~v)\n"
    "        :else       `(mapcat (fn [~k] (for ~more ~body)) ~v)))))\n"
    /* batch 5-lite */
    "(defmacro comment [& _] nil)\n"
    "(defmacro ->clerk-only [& _] nil)\n"   /* notebook-only code (mentat.clerk-utils): dropped */
    "(defmacro ->clerk [& _] nil)\n"
    /* taoensso.timbre logging — no-ops (Emmy warns during simplify) */
    "(defmacro taoensso.timbre/warn [& _] nil) (defmacro taoensso.timbre/info [& _] nil)\n"
    "(defmacro taoensso.timbre/debug [& _] nil) (defmacro taoensso.timbre/error [& _] nil)\n"
    "(defmacro taoensso.timbre/trace [& _] nil) (defmacro taoensso.timbre/spy [& body] (last body))\n"
    "(defmacro taoensso.timbre/warnf [& _] nil) (defmacro taoensso.timbre/errorf [& _] nil)\n"
    "(defmacro defn- [name & body] `(defn ~(with-meta name (assoc (meta name) :private true)) ~@body))\n"
    "(defn vary-meta [x f & args] (with-meta x (apply f (meta x) args)))\n"
    /* c resolves to a type keyword (deftype name, or a host-class stub/keyword);
       compare against the value's (type x). Unknown host classes are keywords
       that simply won't match, so instance? on them is false, as before. */
    /* a protocol resolves to a vector of its method symbols (see defprotocol);
       instance? against one means "does x's type implement it" = satisfies?.
       A host/deftype class resolves to a type keyword: plain type equality. */
    /* protocol (a vector of method syms) -> satisfies?; a class keyword -> the
       type ISA the class, so a supertype like Number matches an int/double too. */
    "(defn instance? [c x] (if (vector? c) (satisfies? c x) (or (isa? (type x) c) (clove/ex-isa?* c x))))\n"
    /* Exception constructors: an ex-info map re-classed, so (catch C e) and
       (instance? C e) see the class the code asked for. */
    "(defn clove/ex-ctor [cls]\n"
    "  (fn ([] (clove/ex-typed* cls (ex-info \"\" {})))\n"
    "      ([msg] (clove/ex-typed* cls (ex-info (str msg) {})))\n"
    "      ([msg c] (clove/ex-typed* cls (ex-info (str msg) {} c)))))\n"
    "(def Throwable. (clove/ex-ctor :Throwable)) (def Exception. (clove/ex-ctor :Exception))\n"
    "(def Error. (clove/ex-ctor :Error)) (def AssertionError. (clove/ex-ctor :AssertionError))\n"
    "(def RuntimeException. (clove/ex-ctor :RuntimeException))\n"
    "(def IllegalArgumentException. (clove/ex-ctor :IllegalArgumentException))\n"
    "(def IllegalStateException. (clove/ex-ctor :IllegalStateException))\n"
    "(def UnsupportedOperationException. (clove/ex-ctor :UnsupportedOperationException))\n"
    "(def ArithmeticException. (clove/ex-ctor :ArithmeticException))\n"
    "(def NumberFormatException. (clove/ex-ctor :NumberFormatException))\n"
    "(def IndexOutOfBoundsException. (clove/ex-ctor :IndexOutOfBoundsException))\n"
    "(def NullPointerException. (clove/ex-ctor :NullPointerException))\n"
    "(def ClassCastException. (clove/ex-ctor :ClassCastException))\n"
    "(def InterruptedException. (clove/ex-ctor :InterruptedException))\n"
    "(defn nnext [s] (next (next s)))\n"
    "(defn find [m k] (when (contains? m k) [k (get m k)]))\n"
    "(defn reduced [x] (cons '**reduced** (cons x nil)))\n"
    "(defn reduced? [x]\n"
    "  (and (list? x) (= '**reduced** (first x))))\n"
    "(defn unreduced [x] (if (reduced? x) (second x) x))\n"
    "(defn ensure-reduced [x] (if (reduced? x) x (reduced x)))\n"
    "(defn key [e] (first e))\n"

    /* defrecord registers its type here so a deftype can be told apart from a
       record (both are tagged maps in clove). map? stays native (records, plain
       maps, AND deftypes all read as maps — instaparse relies on this). */
    "(def clove/record-types (atom #{}))\n"
    "(def clove/map-raw? map?)\n"
    /* coll?, though, must be FALSE for a deftype that isn't a collection (Emmy's
       structures and core.logic's LVar are tagged maps but not collections): a
       tagged map counts as a coll only when it's a record or derives a collection
       interface (Sequential / IPersistentCollection). Plain maps stay colls. */
    "(defn coll? [x]\n"
    "  (or (list? x) (vector? x) (set? x) (sorted? x) (seq? x) (sequential? x)\n"
    "      (and (clove/map-raw? x)\n"
    "           (let [t (get x :clove/type)]\n"
    "             (or (nil? t) (contains? (deref clove/record-types) t)\n"
    "                 (isa? t :clojure.lang.IPersistentCollection))))))\n"
    "(defn map-entry? [x] (and (vector? x) (= 2 (count x))))\n"
    "(defn list* [& args]\n"
    "  (let [r (reverse args)]\n"
    "    (reduce (fn [acc x] (cons x acc)) (seq (first r)) (rest r))))\n"
    "(defn val [e] (second e))\n"
    "(defn ffirst [s] (first (first s)))\n"
    "(defn nfirst [s] (next (first s)))\n"
    "(defn fnext [s] (first (next s)))\n"
    "(defn dorun' [s] (dorun s))\n"
    "(def volatile! atom)\n"
    "(def vreset! reset!)\n"
    "(defmacro vswap! [v f & args] `(reset! ~v (~f @~v ~@args)))\n"
    "(defn swap-vals! [a f & args] (let [old @a] [old (apply swap! a f args)]))\n"
    "(defn reset-vals! [a v] (let [old @a] (reset! a v) [old v]))\n"
    /* a deftype (no longer map?) is sequential? when it derives Sequential —
       check the type tag directly, not map?. */
    "(defn sequential? [x] (boolean (or (list? x) (vector? x) (seq? x)\n"
    "                          (let [t (get x :clove/type)] (and t (isa? t :clojure.lang.Sequential))))))\n"
    "(defn class [x] (if (fn? x) x (or (clove/ex-class* x) (type x))))\n"   /* fn reflects on itself (below) */
    /* synthesize java.lang.reflect.Method info from clove fn arities so libraries
       that compute arity by reflection (emmy.function) work without the JVM */
    "(defn .getDeclaredMethods [c]\n"
    "  (if (fn? c)\n"
    "    (vec (mapcat (fn [a] (let [n (first a) v (second a)]\n"
    "                           (if v [{:nm \"doInvoke\" :pt (vec (repeat n nil))} {:nm \"getRequiredArity\"}]\n"
    "                               [{:nm \"invoke\" :pt (vec (repeat n nil))}]))) (clove/fn-arities c)))\n"
    "    []))\n"
    "(defn .getParameterTypes [m] (:pt m))\n"
    "(defn .getRequiredArity [f] (or (some (fn [a] (when (second a) (first a))) (clove/fn-arities f)) 0))\n"
    /* regexes are strings; the :regex meta makes str/split treat them so */
    "(defn re-pattern [s] (with-meta s {:regex true}))\n"
    "(defn boolean? [x] (or (true? x) (false? x)))\n"
    "(defn nat-int? [x] (and (int? x) (>= x 0)))\n"
    /* Global ad-hoc hierarchy for derive/isa?/defmulti, like clojure.core's
     * *global-hierarchy*: {child #{direct-parents}}. isa? closes it transitively
     * and is vector-aware ([::a ::b] isa [::c ::d] elementwise), which is what
     * multimethod dispatch on multiple args needs. */
    "(def clove/global-hierarchy (atom {}))\n"
    "(defn clove/tag-isa? [c p]\n"
    "  (or (= c p) (boolean (some (fn [x] (clove/tag-isa? x p)) (get (deref clove/global-hierarchy) c)))))\n"
    "(defn isa?\n"
    "  ([c p]\n"
    "   (or (= c p) (= p :default) (clove/tag-isa? c p)\n"  /* :default = Object, universal super */
    "       (and (vector? c) (vector? p) (= (count c) (count p))\n"
    "            (every? identity (map isa? c p)))))\n"
    "  ([h c p] (isa? c p)))\n"          /* clove derive always writes the global hierarchy */
    "(defn parents ([t] (get (deref clove/global-hierarchy) t)) ([h t] (parents t)))\n"
    "(defn ancestors\n"
    "  ([t] (let [ps (get (deref clove/global-hierarchy) t)]\n"
    "         (reduce (fn [acc p] (into (conj acc p) (ancestors p))) #{} ps)))\n"
    "  ([h t] (ancestors t)))\n"
    "(defn descendants\n"
    "  ([t] (set (filter (fn [k] (and (not= k t) (clove/tag-isa? k t))) (keys (deref clove/global-hierarchy)))))\n"
    "  ([h t] (descendants t)))\n"
    "(defn derive\n"
    "  ([t parent] (swap! clove/global-hierarchy update t (fn [s] (conj (or s #{}) parent))) nil)\n"
    "  ([h t parent] (derive t parent)))\n"
    "(defn underive\n"
    "  ([t parent] (swap! clove/global-hierarchy update t disj parent) nil)\n"
    "  ([h t parent] (underive t parent)))\n"
    /* resolve a method by walking the hierarchy: among method keys that dv isa?,
     * pick the most specific (the one that isa? all the other matches). */
    "(defn clove/multi-find\n"
    "  ([t dv] (clove/multi-find t dv nil))\n"
    "  ([t dv prefs]\n"   /* prefs: {dispatch-val #{preferred-over...}} from prefer-method */
    "   (let [ms (filter (fn [e] (isa? dv (key e))) t)]\n"
    "     (when (seq ms)\n"
    "       (val (or (some (fn [e] (when (every? (fn [e2]\n"
    "                                              (or (= e e2) (isa? (key e) (key e2))\n"
    "                                                  (contains? (get prefs (key e)) (key e2))))\n"
    "                                            ms) e)) ms)\n"
    "                (first ms)))))))\n"
    /* clove's collection types ARE the host's Sequential/collection interfaces, so
       derive them — lets a (defmethod f [.. Sequential]) match a vector/list/seq
       dispatch value (e.g. Emmy's partial-derivative on a vector of selectors). */
    "(doseq [c [:clojure.lang.Sequential :clojure.lang.IPersistentVector :clojure.lang.PersistentVector\n"
    "           :clojure.lang.IPersistentCollection :clojure.lang.Indexed :clojure.lang.Associative]]\n"
    "  (derive :vector c))\n"
    "(doseq [c [:clojure.lang.Sequential :clojure.lang.ISeq :clojure.lang.IPersistentList\n"
    "           :clojure.lang.PersistentList :clojure.lang.IPersistentCollection]] (derive :list c))\n"
    "(doseq [c [:clojure.lang.Sequential :clojure.lang.ISeq :clojure.lang.LazySeq\n"
    "           :clojure.lang.IPersistentCollection]] (derive :lazy-seq c))\n"
    "(doseq [c [:clojure.lang.IPersistentMap :clojure.lang.Associative :clojure.lang.PersistentArrayMap\n"
    "           :clojure.lang.PersistentHashMap :clojure.lang.IPersistentCollection]] (derive :map c))\n"
    "(doseq [c [:clojure.lang.IPersistentSet :clojure.lang.PersistentHashSet\n"
    "           :clojure.lang.IPersistentCollection]] (derive :set c))\n"
    /* Iterable / Seqable / java.util.Map — DataScript's seqable? checks these */
    "(def Iterable :java.lang.Iterable) (def java.lang.Iterable :java.lang.Iterable)\n"
    "(def clojure.lang.Seqable :clojure.lang.Seqable) (def java.util.Map :java.util.Map)\n"
    "(doseq [t [:vector :list :lazy-seq :set]]\n"
    "  (derive t :java.lang.Iterable) (derive t :clojure.lang.Seqable))\n"
    "(derive :map :java.util.Map) (derive :map :clojure.lang.Seqable)\n"
    /* clove's numeric types are java.lang.Number subclasses, so (instance? Number n)
       holds — Emmy's v/number? checks exactly this */
    "(doseq [t [:int :double :bigint :ratio]] (derive t :number))\n"
    "(defn every-pred [& ps]\n"
    "  (fn [& args] (every? (fn [p] (every? p args)) ps)))\n"
    "(defn some-fn [& ps]\n"
    "  (fn [& args] (or (some (fn [p] (some p args)) ps) false)))\n"
    "(defn memoize [f]\n"
    "  (let [cache (atom {})]\n"
    "    (fn [& args]\n"
    "      (let [hit (get @cache args :clove/memo-miss)]\n"
    "        (if (= hit :clove/memo-miss)\n"
    "          (let [v (apply f args)] (swap! cache assoc args v) v)\n"
    "          hit)))))\n"
    "(defn take-last [n coll] (seq (drop (max 0 (- (count coll) n)) coll)))\n"
    "(defn drop-last\n"
    "  ([coll] (drop-last 1 coll))\n"
    "  ([n coll] (take (max 0 (- (count coll) n)) coll)))\n"
    "(defn update-keys [m f]\n"
    "  (let [r (persistent! (reduce (fn [t kv] (assoc! t (f (nth kv 0)) (nth kv 1))) (transient {}) m))]\n"
    "    (if (meta m) (with-meta r (meta m)) r)))\n"
    "(defn update-vals [m f]\n"
    "  (let [r (persistent! (reduce (fn [t kv] (assoc! t (nth kv 0) (f (nth kv 1)))) (transient {}) m))]\n"
    "    (if (meta m) (with-meta r (meta m)) r)))\n"
    /* defonce: evaluating a bare unbound symbol throws — catch it and def.
     * Keeps atoms etc. alive across re-evaluation (notebook saves, reloads). */
    "(defmacro defonce [n e] `(try ~n nil (catch Exception ex# (def ~n ~e))))\n"
    "(defmacro time [expr]\n"
    "  `(let [t0# (clove/now-ms*) v# ~expr]\n"
    "     (println (str \"Elapsed time: \" (- (clove/now-ms*) t0#) \" msecs\"))\n"
    "     v#))\n"
    /* == (numeric value-equality across the tower, 1 == 1.0) is a native prim. */
    "(defn distinct? [& xs] (= (count xs) (count (set xs))))\n"
    /* +' -' *' are real auto-promoting natives now (see prim_*q); inc'/dec'
     * are defined just below in terms of them */
    /* deftype, tolerated: defines a Name. constructor returning a plain map
     * of fields; interface method bodies are ignored. Enough for files that
     * define a type they rarely use to still load. */
    /* Real deftype: an instance is a map tagged {:clove/type :T} (so `type` and
       protocol multimethods dispatch on it) whose MUTABLE fields are atoms.
       Method bodies are rewritten so a field read becomes (:f this) — deref'd
       for mutable fields — and (set! f v) becomes (reset! (:f this) v), then
       registered as defmethods on :T. Field metadata (^:unsynchronized-mutable
       etc.) marks a field mutable; bare fields are immutable values. */
    "(defn clove/field-mut? [f]\n"
    "  (let [m (meta f)] (boolean (or (:unsynchronized-mutable m) (:volatile-mutable m) (:mutable m)))))\n"
    /* symbols bound by a binding pattern (so deftype-walk can drop them from
       fset — a local shadows a same-named field). */
    "(defn clove/binding-syms [pat]\n"
    "  (cond (symbol? pat) (if (= pat '&) #{} #{pat})\n"
    "        (vector? pat) (reduce into #{} (map clove/binding-syms pat))\n"
    "        (map? pat) (into (set (concat (:keys pat) (when (symbol? (:as pat)) [(:as pat)])))\n"
    "                         (mapcat clove/binding-syms (filter (complement keyword?) (keys pat))))\n"
    "        :else #{}))\n"
    "(defn clove/deftype-walk-qq [form fset mset this]\n"
    /* inside a quasiquote TEMPLATE: everything is data except the payloads of
       unquote / unquote-splicing — only those are live code to rewrite.
       Macroexpanding or field-substituting the template itself mangles it
       (core.match's BindNode method emits \`(let [~@bindings] ..) — the
       template let got macroexpanded and its binding vector emptied). */
    "  (cond\n"
    "    (and (list? form) (symbol? (first form))\n"
    "         (contains? #{'unquote 'clojure.core/unquote\n"
    "                      'unquote-splicing 'clojure.core/unquote-splicing} (first form)))\n"
    "      (list (first form) (clove/deftype-walk (second form) fset mset this))\n"
    "    (list? form)   (apply list (map (fn [x] (clove/deftype-walk-qq x fset mset this)) form))\n"
    "    (vector? form) (mapv (fn [x] (clove/deftype-walk-qq x fset mset this)) form)\n"
    "    (map? form)    (into {} (map (fn [kv] [(clove/deftype-walk-qq (first kv) fset mset this)\n"
    "                                           (clove/deftype-walk-qq (second kv) fset mset this)]) form))\n"
    "    :else form))\n"
    "(defn clove/deftype-walk [form fset mset this]\n"
    /* macroexpand this node so macros that GENERATE field reads or (set! field
       ..) (e.g. tools.reader's update!) are rewritten too — but STOP at a set!
       form so it stays a set! for the rewrite below (set! is a special form, so macroexpand leaves it). */
    "  (let [form (loop [f form]\n"
    "               (if (and (list? f) (= 'set! (first f))) f\n"
    "                 (let [e (macroexpand-1 f)] (if (= e f) f (recur e)))))]\n"
    "  (cond\n"
    "    (and (symbol? form) (contains? fset form))\n"
    "      (let [a (list (keyword (str form)) this)]\n"
    "        (if (contains? mset form) (list 'deref a) a))\n"
    "    (and (list? form) (= 'set! (first form)) (symbol? (second form))\n"
    "         (contains? mset (second form)))\n"
    "      (list 'reset! (list (keyword (str (second form))) this)\n"
    "            (clove/deftype-walk (nth form 2) fset mset this))\n"
    /* let, let-star and loop: binding NAMES shadow fields. Walk each value with
       the fields visible at that point, then walk the body with shadowed fields
       removed, so (loop [state state] ..) keeps the loop var a local. */
    "    (and (list? form) (contains? #{'let 'let* 'loop} (first form)) (vector? (second form)))\n"
    "      (let [acc (reduce (fn [a [b v]]\n"
    "                          {:fs (reduce disj (:fs a) (clove/binding-syms b))\n"
    "                           :bs (conj (:bs a) b (clove/deftype-walk v (:fs a) mset this))})\n"
    "                        {:fs fset :bs []} (partition 2 (second form)))]\n"
    "        (apply list (first form) (vec (:bs acc))\n"
    "               (map (fn [x] (clove/deftype-walk x (:fs acc) mset this)) (drop 2 form))))\n"
    "    (and (list? form) (= 'quote (first form))) form\n"
    "    (and (list? form) (= 'quasiquote (first form)))\n"
    "      (list 'quasiquote (clove/deftype-walk-qq (second form) fset mset this))\n"
    "    (list? form)   (apply list (map (fn [x] (clove/deftype-walk x fset mset this)) form))\n"
    "    (vector? form) (mapv (fn [x] (clove/deftype-walk x fset mset this)) form)\n"
    "    (map? form)    (into {} (map (fn [kv] [(clove/deftype-walk (first kv) fset mset this)\n"
    "                                           (clove/deftype-walk (second kv) fset mset this)]) form))\n"
    "    :else form)))\n"
    "(defmacro deftype [tname fields & specs]\n"
    "  (let [tkw   (keyword (str tname))\n"
    "        fsyms (vec fields)\n"
    "        fset  (set fsyms)\n"
    "        mset  (set (filter some? (map (fn [f] (when (clove/field-mut? f) f)) fields)))\n"
    "        ms    (filter list? specs)\n"
    "        _     (doseq [m ms] (clove/note-method! (first m)))\n"
    /* every declared marker interface / protocol (definterface -> a keyword,
       imported class -> a keyword) becomes a parent of this type, so
       (instance? IBindable x) / (sequential? x) work via the hierarchy. */
    "        ifaces (filter symbol? specs)\n"
    "        kvs   (mapcat (fn [s] [(keyword (str s)) (if (contains? mset s) (list 'atom s) s)]) fsyms)]\n"
    "    `(do\n"
    "       (def ~tname ~tkw)\n"
    "       (defn ~(symbol (str tname \".\")) ~fsyms\n"
    "         (hash-map :clove/type ~tkw ~@kvs))\n"
    "       (def ~(symbol (str \"->\" tname)) ~(symbol (str tname \".\")))\n"
    "       ~@(map (fn [i] `(let [k# (clove/resolve-maybe '~i)]\n"
    "                         (when (and (keyword? k#) (not (contains? clove/no-derive-kinds k#)))\n"
    "                           (derive ~tkw k#)))) ifaces)\n"
    /* group method forms by name -> one multi-arity fn per (type,name), so a
       protocol method with several arities (e.g. IFn invoke) doesn't collide */
    "       ~@(map (fn [g]\n"
    "                (let [mname (first g)\n"
    "                      arities (map (fn [m]\n"
    "                                     (let [oparams (vec (second m)) othis (first oparams)\n"
    "                                           this (if (= othis '_) (gensym \"this\") othis)\n"
    "                                           params (assoc oparams 0 this)\n"
    "                                           body (map (fn [x] (clove/deftype-walk x fset mset this)) (drop 2 m))]\n"
    "                                       `(~params ~@body)))\n"
    "                                   (second g))]\n"
    "                  `(clove/reg-method! '~mname ~tkw (fn ~@arities))))\n"
    "              (group-by first ms))\n"
    "       ~tkw)))\n"
    /* PersistentQueue: a vector tagged {:clove/queue true} — conj at the
     * back (meta survives), peek/pop at the FRONT (true FIFO; pop is a
     * subvec, and conj onto that slice is O(1)). */
    "(def clojure.lang.PersistentQueue/EMPTY (with-meta [] {:clove/queue true}))\n"
    "(defn clove/queue? [x] (and (vector? x) (get (meta x) :clove/queue)))\n"
    /* Java-interop shims: enough for the canonical md5 idiom and common
     * static calls to run verbatim. Method symbols (.foo) are plain
     * globals here. */
    "(defn .indexOf [coll x]\n"
    "  (if (string? coll)\n"
    "    (or (str/index-of coll x) -1)\n"
    "    (loop [i 0 s (seq coll)]\n"
    "      (cond (nil? s) -1\n"
    "            (= (first s) x) i\n"
    "            :else (recur (inc i) (next s))))))\n"
    /* Math/{sqrt,cbrt,pow,floor,ceil,round,abs,trunc}, the trig/hyperbolic
     * family, exp/log{,10,2,1p}/expm1, erf/erfc/gamma/loggamma, and the
     * constants Math/PI and Math/E are all already natives */
    "(def clove/digit-chars \"0123456789abcdefghijklmnopqrstuvwxyz\")\n"
    "(defn Character/digit [c radix]\n"
    "  (let [i (str/index-of clove/digit-chars (str/lower-case (str c)))]\n"
    "    (if (and i (< i radix)) i -1)))\n"
    "(defn Character/isWhitespace [c]\n"
    "  (let [n (int c)] (or (= n 32) (= n 9) (= n 10) (= n 13) (= n 12) (= n 11))))\n"
    "(defn Character/isDigit [c] (let [n (int c)] (and (>= n 48) (<= n 57))))\n"
    "(defn Character/valueOf [c] c)\n"
    /* java.lang.System statics */
    "(defn System/getenv ([] {}) ([k] (clove/env* k)))\n"
    "(defn System/exit ([] (clove/exit* 0)) ([n] (clove/exit* n)))\n"
    "(defn System/gc [] (gc) nil)\n"
    "(defn System/currentTimeMillis [] (quot (clove/now-us*) 1000))\n"
    /* Apache Commons Math integer gcd, used by Emmy's rational-function simplifier */
    "(defn ArithmeticUtils/gcd [a b]\n"
    "  (let [a (if (neg? a) (- a) a) b (if (neg? b) (- b) b)]\n"
    "    (loop [a a b b] (if (zero? b) a (recur b (rem a b))))))\n"
    "(defn .gcd [a b] (ArithmeticUtils/gcd a b))\n"
    /* stopwatch.core/start returns an elapsed-nanos fn; clove has no real clock,
       so report 0 (Emmy's simplifier stopwatch then never times out) */
    "(defn stopwatch.core/start [] (constantly 0))\n"
    "(def clove/rt-id (atom 0))\n"   /* clojure.lang.RT/nextID: monotonic unique ids (core.logic lvars) */
    "(defn clojure.lang.RT/nextID [] (swap! clove/rt-id inc))\n"
    /* RT array ops (persistent-sorted-set's arrays.cljc expands aget/aset to these) */
    "(defn clojure.lang.RT/aget [a i] (aget a i))\n"
    "(defn clojure.lang.RT/aset [a i v] (aset a i v))\n"
    "(defn clojure.lang.RT/alength [a] (alength a))\n"
    "(defn clojure.lang.RT/assoc [m k v] (assoc m k v))\n"
    "(defn clojure.lang.RT/get ([m k] (get m k)) ([m k d] (get m k d)))\n"
    "(defn clojure.lang.RT/conj [c x] (conj c x))\n"
    "(defn clojure.lang.RT/count [c] (count c))\n"
    "(defn clojure.lang.RT/nth ([c i] (nth c i)) ([c i d] (nth c i d)))\n"
    "(defn clojure.lang.RT/seq [c] (seq c))\n"
    "(defn clojure.lang.RT/iter [c] (clojure.lang.RT/seq c))\n"
    "(defn clojure.lang.Numbers/compare [x y] (cond (< x y) -1 (> x y) 1 :else 0))\n"
    "(defn clojure.lang.Numbers/toRatio [x] (rationalize x))\n"   /* clove ratios already support numerator/denominator */
    "(defn clojure.lang.Numbers/divide [x y] (/ x y))\n"
    "(defn Integer/compare [x y] (cond (< x y) -1 (> x y) 1 :else 0))\n"
    "(defn Long/compare [x y] (cond (< x y) -1 (> x y) 1 :else 0))\n"
    "(defn .compareTo [x y] (compare x y))\n"
    /* mutable java.util collections as atoms over a persistent coll (DataScript's
       serialization buffers + query_v3). clove's (pkg.Class. ..) resolves to the
       short ctor name. */
    "(defn .toArray [c] (object-array (deref c)))\n"
    "(defn .disjoin [s x] (disj s x))\n"
    "(defn .isArray [_] false)\n"   /* clove arrays are vectors, not host array classes */
    /* java.io char readers over a string, for libs like clojure.data.csv: a
       reader is {:clove/type <class-kw> :rdr (atom {:s :pos :pb})}; .read returns
       the next codepoint (or -1), .unread pushes one back. */
    "(defn StringReader. [s] {:clove/type :java.io.Reader :rdr (atom {:s (str s) :pos 0 :pb nil})})\n"
    "(defn PushbackReader. ([r] (assoc r :clove/type :java.io.PushbackReader))\n"
    "                      ([r _] (assoc r :clove/type :java.io.PushbackReader)))\n"
    "(defn .read [r] (let [a (:rdr r) m (deref a)]\n"
    "                  (if-some [pb (:pb m)] (do (swap! a assoc :pb nil) pb)\n"
    "                    (let [s (:s m) pos (:pos m)]\n"
    "                      (if (< pos (count s)) (do (swap! a assoc :pos (inc pos)) (int (nth s pos))) -1)))))\n"
    "(defn .unread [r ch] (swap! (:rdr r) assoc :pb (long ch)) nil)\n"
    /* java.io char writer: a StringBuilder prints as its content, so (str w)
       yields what was written. .write takes a string or an int codepoint. */
    "(defn StringWriter. [] (StringBuilder.))\n"
    "(defn .write [w x] (.append w (if (number? x) (char x) x)) nil)\n"
    "(defn .flush [_] nil)\n"
    "(defn .first [c] (first c))\n"
    "(defn System/nanoTime [] (long (* (clove/now-ms*) 1000000.0)))\n"
    "(defn System/lineSeparator [] \"\\n\")\n"
    /* *in* / with-in-str + a LispReader$StringReader shim: instaparse unescapes
     * grammar strings by reading them through the JVM reader. clove has no such
     * machinery, but unescaping a string literal IS what read-string does, so
     * the StringReader collapses to (read-string (str "\"" *in*)). */
    "(def ^:dynamic *in* nil)\n"
    /* java reflection: clove has no classes — inert */
    /* a class clove does not model is ClassNotFoundException, so the usual
       (try (Class/forName "x.Y") ... (catch ClassNotFoundException _ ..))
       feature probe takes the fallback; java.* and clojure.* stay nil */
    "(defn Class/forName [n & _]\n"
    "  (if (re-find #\"^(java|javax|clojure)\\.\" (str n)) nil\n"
    "    (throw (clove/ex-typed* :ClassNotFoundException (ex-info (str n) {})))))\n"
    "(defn .getName [x] (if (and (map? x) (:nm x)) (:nm x) (str x)))\n"   /* :nm = synthetic Method */
    "(defn .getSimpleName [x] (str x))\n"
    /* threads: clove is single-threaded, so one stable identity/id */
    "(defn Thread/currentThread [] :main-thread)\n"
    "(defn .getId [_] 0)\n"
    /* primitive TYPE fields (reflection tables) -> clove type keywords */
    "(def Character/TYPE :char) (def Integer/TYPE :int) (def Long/TYPE :int)\n"
    "(def Double/TYPE :double) (def Float/TYPE :double) (def Boolean/TYPE :bool)\n"
    "(def Byte/TYPE :int) (def Short/TYPE :int) (def Void/TYPE nil)\n"
    "(def Integer/MAX_VALUE 2147483647) (def Integer/MIN_VALUE -2147483648)\n"
    "(def Long/MAX_VALUE 9223372036854775807) (def Long/MIN_VALUE -9223372036854775808)\n"
    "(def Byte/MIN_VALUE -128) (def Byte/MAX_VALUE 127)\n"
    "(def Short/MIN_VALUE -32768) (def Short/MAX_VALUE 32767)\n"
    "(def Character/MIN_VALUE 0) (def Character/MAX_VALUE 65535)\n"
    "(def Character/MAX_CODE_POINT 1114111)\n"
    "(def Double/POSITIVE_INFINITY ##Inf) (def Double/NEGATIVE_INFINITY ##-Inf)\n"
    "(def Double/NaN ##NaN) (def Double/MAX_VALUE 1.7976931348623157E308) (def Double/MIN_VALUE 4.9E-324)\n"
    "(defn Double/isNaN [x] (clove/nan?* x)) (defn Double/isInfinite [x] (or (= x ##Inf) (= x ##-Inf)))\n"
    "(defn Long/bitCount [n]\n"
    "  (loop [n n c 0] (if (zero? n) c (recur (unsigned-bit-shift-right n 1) (+ c (bit-and n 1))))))\n"
    "(def bit-count Long/bitCount)\n"
    "(defn Long/numberOfLeadingZeros [n]\n"
    "  (if (zero? n) 64 (loop [n n c 0] (if (neg? n) c (recur (bit-shift-left n 1) (inc c))))))\n"
    "(defn Long/numberOfTrailingZeros [n]\n"
    "  (if (zero? n) 64 (loop [n n c 0] (if (odd? n) c (recur (unsigned-bit-shift-right n 1) (inc c))))))\n"
    "(defn Integer/numberOfLeadingZeros [n] (- (Long/numberOfLeadingZeros (bit-and n 0xFFFFFFFF)) 32))\n"
    "(def Integer/bitCount Long/bitCount)\n"
    /* StringBuilder: an atom holding a string; the .methods code uses to build
       tokens. .length/.charAt/.toString also accept a plain string. */
    "(defn StringBuilder. ([] {:clove/type :StringBuilder :v (atom \"\")})\n"
    "  ([s] {:clove/type :StringBuilder :v (atom (str s))}))\n"
    "(defn clove/sb-str [o] (if (and (map? o) (= :StringBuilder (:clove/type o))) (deref (:v o)) (str o)))\n"
    "(defn .append\n"
    "  ([sb x] (swap! (:v sb) str x) sb)\n"
    "  ([sb buf off len]   ; StringBuilder.append(char[] off len) — buf holds codepoints\n"
    "   (swap! (:v sb) str (apply str (map char (take len (drop off (seq buf)))))) sb))\n"
    /* A deftype that implements an interface method whose name collides with a
       built-in string .method (e.g. CharSequence length/charAt/subSequence on
       instaparse's Segment): prefer the deftype's own method for instances. */
    "(defn clove/dt-method [mname o]\n"
    "  (when (and (map? o) (get o :clove/type))\n"
    "    (get-in (deref clove/deftype-methods) [mname (get o :clove/type)])))\n"
    /* coerce any CharSequence (a string, or a deftype like Segment with
       length/charAt) to a plain string — clove's regex needs a real string */
    "(defn clove/cs->str [s]\n"
    "  (if (and (map? s) (get s :clove/type))\n"
    "    (apply str (map (fn [i] (.charAt s i)) (range (.length s))))\n"
    "    (str s)))\n"
    "(defn .length [o] (if-let [m (clove/dt-method 'length o)] (m o) (count (clove/sb-str o))))\n"
    "(defn .charAt [o i] (if-let [m (clove/dt-method 'charAt o)] (m o i) (nth (clove/sb-str o) i)))\n"
    "(defn .toUpperCase [o] (str/upper-case (clove/sb-str o)))\n"
    "(defn .toLowerCase [o] (str/lower-case (clove/sb-str o)))\n"
    "(defn .deleteCharAt [sb i]\n"
    "  (let [s (deref (:v sb))] (reset! (:v sb) (str (subs s 0 i) (subs s (inc i))))) sb)\n"
    "(defn .setLength [sb n] (reset! (:v sb) (subs (deref (:v sb)) 0 n)) sb)\n"
    /* java.util.regex Matcher over clove's own regex: re-matches returns the
       whole match (no groups) or a [whole g1 g2 ..] vector. */
    "(defn .matcher [pat s] (atom {:pat pat :s (clove/cs->str s) :groups nil}))\n"
    /* Matcher.lookingAt: match anchored at the front (a prefix, not the whole
       string). Stores groups like .matches so .group reads them. */
    "(defn .lookingAt [m]\n"
    "  (let [r (clove/re-match-front (:pat (deref m)) (:s (deref m)))]\n"
    "    (swap! m assoc :groups (cond (vector? r) r (string? r) [r] :else nil))\n"
    "    (boolean r)))\n"
    "(defn .group ([m] (.group m 0))\n"
    "  ([m n] (when-let [g (:groups (deref m))] (nth g n nil))))\n"
    /* BigInteger / BigInt / Numbers: clove integers are all int64, so collapse
       the bignum machinery (used by tools.reader's match-int) to plain ints. */
    /* two Java ctors: (String val, int radix) parses; (int signum, byte[] mag)
       is the MD5 idiom. */
    "(defn BigInteger.\n"
    "  ([s] (parse-long (str s)))\n"
    "  ([a b] (if (string? a) (Integer/parseInt a (int b))\n"
    "           (* a (reduce (fn [n x] (+ (* n 256) (bit-and x 255))) 0N b)))))\n"
    "(defn .bitLength [n] 1)\n"          /* always < 64 -> the long path */
    "(defn .negate [n] (- n))\n"
    "(def BigInt/fromBigInteger identity)\n"
    "(def Numbers/reduceBigInt identity)\n"
    /* java.lang.String instance methods over clove strings */
    "(defn .endsWith [s suf] (str/ends-with? (str s) suf))\n"
    "(defn .startsWith ([s pre] (str/starts-with? (str s) pre))\n"
    "  ([s pre off] (clove/str-starts-at? (str s) pre off)))\n"
    "(defn .substring ([s a] (subs (str s) a)) ([s a b] (subs (str s) a b)))\n"
    "(defn .replace [s old new] (clojure.string/replace (str s) old new))\n"  /* String.replace: literal */
    "(defn String/valueOf [x] (str x))\n"
    "(defn .toString [x] (str x))\n"
    "(defn .subSequence [s a b]\n"
    "  (if-let [m (clove/dt-method 'subSequence s)] (m s a b) (subs (str s) a b)))\n"
    "(defn .contains [s x]\n"
    "  (cond (string? s) (str/includes? s (str x))\n"
    "        (or (set? s) (map? s)) (contains? s x)\n"
    "        (= :atom (type s)) (recur (deref s) x)\n"  /* HashSet./HashMap. shims */
    "        :else (boolean (some (fn [e] (= e x)) s))))\n"
    "(defn .trim [s] (str/trim (str s)))\n"
    "(defn array-map [& kvs] (apply hash-map kvs))\n"
    "(defn Double/parseDouble [s]\n"
    "  (or (parse-double (str s)) (throw (NumberFormatException. (str \"For input string: \\\"\" s \"\\\"\")))))\n"
    "(def Float/parseFloat Double/parseDouble)\n"
    /* STM refs: clove is single-threaded, so atoms model refs exactly */
    /* sorted colls: approximated as unsorted (clove has no ordered colls) */
    /* sorted-set/-by, sorted-map/-by, sorted?, subseq, rsubseq are native */
    "(def clojure.edn/read-string read-string)\n"
    "(def clojure.edn/read read-string)\n"
    /* ── clojure.core completeness (fns SCI and other libs enumerate) ── */
    /* predicates */
    "(defn any? [_] true)\n"
    "(defn associative? [x] (or (map? x) (vector? x)))\n"
    "(defn counted? [x] (or (vector? x) (map? x) (set? x) (string? x)))\n"
    "(defn indexed? [x] (vector? x))\n"
    "(defn seqable? [x] (or (nil? x) (coll? x) (string? x) (seq? x)))\n"
    "(defn reversible? [x] (vector? x))\n"
    "(defn float? [x] (double? x))\n"
    "(defn bigint? [x] (= (type x) :bigint))\n"
    "(defn integer? [x] (or (int? x) (bigint? x)))\n"
    "(defn ratio? [x] (= (type x) :ratio))\n"
    "(defn rational? [x] (or (integer? x) (ratio? x) (decimal? x)))\n"
    "(defn volatile? [x] (= :atom (type x)))\n"   /* realized?: Tier 3.5 */
    "(defn inst? [x] (boolean (and (map? x) (#{:Date :Instant} (:clove/type x)))))\n"
    "(defn uri? [_] false) (defn uuid? [x] (and (map? x) (= :UUID (:clove/type x))))\n"
    "(defn object? [x] (some? x))\n"
    /* the JVM Compiler's special forms (so `let`/`fn`/`loop` are false: macros) */
    "(def clove/special-forms '#{if do def let* fn* loop* recur quote var throw try catch finally\n"
    "  new set! . & case* letfn* deftype* reify* monitor-enter monitor-exit clojure.core/import*})\n"
    "(defn special-symbol? [s] (contains? clove/special-forms s))\n"
    /* bytes? is native; clove seqs are unchunked, so chunked-seq? is honestly false */
    "(defn array? [_] false) (defn chunked-seq? [_] false)\n"
    "(defn reader-conditional? [x] (and (map? x) (= :ReaderConditional (:clove/type x))))\n"
    "(defn tagged-literal? [x] (and (map? x) (= :TaggedLiteral (:clove/type x))))\n"
    "(defn undefined? [x] (nil? x)) (defn keyword-identical? [a b] (= a b))\n"
    "(defn neg-int? [x] (and (int? x) (neg? x))) (defn pos-int? [x] (and (int? x) (pos? x)))\n"
    /* numeric coercions: int/long give a Long (int64; there is no 32-bit int) */
    "(defn byte [x] (int x)) (defn short [x] (int x)) (defn long [x] (int x))\n"
    "(defn num [x] x) (defn bigdec [x] (clove/->bd x))\n"
    /* A BigInt at any size: (+ 0N n) keeps an integer's value and makes it
       a BigInt (contagion). Doubles go through bigdec, i.e. Java's
       BigDecimal.valueOf, so (bigint 1e30) is exact like the JVM's.
       biginteger is the same type here: java.math.BigInteger has no
       separate representation, so it prints with the N suffix. */
    "(defn bigint [x] (cond (bigint? x) x\n"
    "                       (string? x) (read-string (str x \"N\"))\n"
    "                       (int? x) (+ 0N x)\n"
    "                       (double? x) (bigint (bigdec x))\n"
    "                       (decimal? x) (bigint (clove/bd->ratio x))\n"
    "                       (ratio? x) (+ 0N (quot (numerator x) (denominator x)))\n"
    "                       :else (+ 0N (int x))))\n"
    "(defn biginteger [x] (bigint x))\n"
    /* rationalize: exact ratio from a double's shortest decimal repr (str x
     * matches Java's Double.toString, so this tracks JVM semantics:
     * (rationalize 0.1) => 1/10). The digits are a BigInt, so a whole result
     * is one too: (rationalize 2.0) => 2N, as on the JVM. */
    "(defn rationalize [x]\n"
    "  (if (decimal? x) (clove/bd->ratio x)\n"
    "  (if (double? x)\n"
    "    (let [s (str x)\n"
    "          [mant expo] (str/split s \"E\")\n"
    "          e (if expo (parse-long expo) 0)\n"
    "          neg (str/starts-with? mant \"-\")\n"
    "          mant (if neg (subs mant 1) mant)\n"
    "          [ip fp] (str/split mant \".\")\n"
    "          fp (or fp \"\")\n"
    "          n (bigint (str ip fp))\n"
    "          n (if neg (- n) n)\n"
    "          k (- (count fp) e)]\n"
    "      (if (pos? k)\n"
    "        (/ n (reduce *' (repeat k 10)))\n"
    "        (* n (reduce *' (repeat (- k) 10)))))\n"
    "    x)))\n"
    "(defn double [x] (* 1.0 x)) (defn float [x] (* 1.0 x))\n"
    /* unchecked-add/-subtract/-multiply are natives that wrap (+ - * throw
       "long overflow"); the rest derive from them. The -int variants wrap at
       64 bits, not 32 -- there is no int type here. */
    "(defn inc' [x] (+' x 1)) (defn dec' [x] (-' x 1))\n"   /* auto-promoting inc/dec */
    "(defn unchecked-dec [x] (unchecked-subtract x 1)) (defn unchecked-inc [x] (unchecked-add x 1))\n"
    "(defn unchecked-negate [x] (unchecked-subtract x))\n"
    "(def unchecked-add-int unchecked-add) (def unchecked-subtract-int unchecked-subtract)\n"
    "(def unchecked-multiply-int unchecked-multiply)\n"
    "(def unchecked-dec-int unchecked-dec) (def unchecked-inc-int unchecked-inc) (def unchecked-negate-int unchecked-negate)\n"
    "(def unchecked-divide-int quot) (def unchecked-remainder-int rem)\n"
    "(def unchecked-int int) (def unchecked-long int)\n"
    /* narrowing casts wrap to two's complement, as Java's (byte)/(short)/(char) */
    "(defn unchecked-byte [x] (let [b (bit-and (long x) 0xFF)] (if (< b 128) b (- b 256))))\n"
    "(defn unchecked-short [x] (let [b (bit-and (long x) 0xFFFF)] (if (< b 32768) b (- b 65536))))\n"
    "(defn unchecked-char [x] (char (bit-and (if (char? x) (int x) (long x)) 0xFFFF)))\n"
    "(def unchecked-float float) (def unchecked-double double)\n"
    /* array coercions are identity; the *-array CONSTRUCTORS are defined later,
       after clove's real (transient-backed, mutable) int-array exists */
    "(def booleans identity) (def chars identity) (def doubles identity) (def longs identity)\n"
    "(def ints identity) (def floats identity) (def shorts identity) (def bytes identity)\n"
    /* misc */
    "(defn bounded-count [n coll] (loop [i 0 s (seq coll)] (if (and s (< i n)) (recur (inc i) (next s)) i)))\n"
    "(defn comparator [f] (fn [a b] (cond (f a b) -1 (f b a) 1 :else 0)))\n"
    /* Fisher-Yates over a transient: swap slot i with a uniform j in [0, i] */
    "(defn shuffle [coll]\n"
    "  (let [v (vec coll)]\n"
    "    (loop [t (transient v) i (dec (count v))]\n"
    "      (if (pos? i)\n"
    "        (let [j (rand-int (inc i)) x (nth t i)]\n"
    "          (recur (assoc! (assoc! t i (nth t j)) j x) (dec i)))\n"
    "        (persistent! t)))))\n"
    "(defn replace\n"
    "  ([smap] (map (fn [x] (if (contains? smap x) (get smap x) x))))\n"
    "  ([smap coll] ((if (vector? coll) mapv map) (fn [x] (if (contains? smap x) (get smap x) x)) coll)))\n"
    "(defn replicate [n x] (repeat n x))\n"
    "(defn nthnext [coll n] (loop [n n s (seq coll)] (if (and (pos? n) s) (recur (dec n) (next s)) s)))\n"

    /* supers: a type's ancestors in the hierarchy deftype/defrecord derive from
       their declared interfaces; nil when there are none, as on the JVM */
    "(defn supers [c] (not-empty (set (ancestors c))))\n"
    /* Compiler/munge's CHAR_MAP; `.` is kept, as Clojure keeps it */
    "(def clove/munge-map {\\- \"_\" \\: \"_COLON_\" \\+ \"_PLUS_\" \\> \"_GT_\" \\< \"_LT_\" \\= \"_EQ_\"\n"
    "  \\~ \"_TILDE_\" \\! \"_BANG_\" \\@ \"_CIRCA_\" \\# \"_SHARP_\" \\' \"_SINGLEQUOTE_\" \\\" \"_DOUBLEQUOTE_\"\n"
    "  \\% \"_PERCENT_\" \\^ \"_CARET_\" \\& \"_AMPERSAND_\" \\* \"_STAR_\" \\| \"_BAR_\" \\{ \"_LBRACE_\"\n"
    "  \\} \"_RBRACE_\" \\[ \"_LBRACK_\" \\] \"_RBRACK_\" \\/ \"_SLASH_\" \\\\ \"_BSLASH_\" \\? \"_QMARK_\"})\n"
    "(defn munge [s] (let [m (apply str (map (fn [c] (get clove/munge-map c c)) (str s)))]\n"
    "  (if (symbol? s) (symbol m) m)))\n"
    "(defn namespace-munge [ns] (clojure.string/replace (str ns) \"-\" \"_\"))\n"
    /* promise/deliver/future are real (fiber-scheduler-backed, blocking deref)
       — defined in Tier 3.5 after deftype exists. */
    "(defn line-seq [rdr]\n"
    "  (if (and (map? rdr) (= :LineReader (get rdr :clove/type)))\n"
    "    (let [ls (deref (get rdr :lines))]\n"
    "      (reset! (get rdr :lines) ())\n"
    "      (seq ls))\n"
    "    (let [s (str rdr)]\n"
    "      (seq (str/split-lines (or (clove/slurp-maybe s) s))))))\n"
    "(defn iterator-seq [x] (seq x)) (defn enumeration-seq [x] (seq x))\n"
    "(defn array-seq [x] (seq x)) (defn xml-seq [x] (seq x))\n"
    "(defn ex-cause [e] (when (map? e) (:cause e)))\n"
    "(defn tagged-literal [tag form] {:clove/type :TaggedLiteral :tag tag :form form})\n"
    "(defn compare-and-set! [a old new] (if (identical? (deref a) old) (do (reset! a new) true) false))\n"
    "(defn random-uuid []\n"
    "  (let [h (fn [n] (apply str (map (fn [_] (nth \"0123456789abcdef\" (rand-int 16))) (range n))))]\n"
    "    {:clove/type :UUID :s (str (h 8) \"-\" (h 4) \"-4\" (h 3) \"-\" (nth \"89ab\" (rand-int 4)) (h 3) \"-\" (h 12))}))\n"
    /* parse-uuid: nil for a malformed string, as Clojure 1.11 */
    "(defn parse-uuid [s] (when (re-matches #\"[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\" s)\n"
    "  {:clove/type :UUID :s (str/lower-case s)}))\n"
    "(defn hash-ordered-coll [c] (hash (vec c))) (defn hash-unordered-coll [c] (hash (set c)))\n"
    "(defn hash-combine [a b] (bit-xor (hash a) (hash b)))\n"

    "(defn random-sample\n"
    "  ([prob] (filter (fn [_] (< (rand) prob))))\n"
    "  ([prob coll] (filter (fn [_] (< (rand) prob)) coll)))\n"
    /* chunked-seq stubs (clove seqs are unchunked) */
    "(defn chunk-buffer [_] (atom [])) (defn chunk-append [b x] (swap! b conj x) nil)\n"
    "(defn chunk [b] (deref b)) (defn chunk-cons [c s] (concat c s))\n"
    "(defn chunk-first [s] (first s)) (defn chunk-rest [s] (rest s)) (defn chunk-next [s] (next s))\n"
    /* misc remaining */
    /* bean: :class plus a typed instance's own fields (no JVM getters here) */
    "(defn bean [x] (assoc (if (and (map? x) (:clove/type x)) (into {} (remove (fn [[k _]] (= \"clove\" (namespace k)))) x) {})\n"
    "                      :class (class x)))\n"
    /* demunge (clojure.main/demunge): undo munge, longest token first */
    "(defn demunge [s]\n"
    "  (let [toks (sort-by (comp - count) (vals (dissoc clove/munge-map \\-)))\n"
    "        back (into {} (map (fn [[c t]] [t (str c)]) (dissoc clove/munge-map \\-)))]\n"
    "    (loop [s (str s) out \"\"]\n"
    "      (if (empty? s) out\n"
    "        (if-let [t (some (fn [t] (when (clojure.string/starts-with? s t) t)) toks)]\n"
    "          (recur (subs s (count t)) (str out (back t)))\n"
    "          (recur (subs s 1) (str out (if (= \\_ (first s)) \"-\" (first s)))))))))\n"
    "(def clojure.main/demunge demunge)\n"
    "(defn update-proxy [& _] nil) (defn proxy-mappings [_] {}) (defn proxy-call-with-super [f _ _] (f))\n"
    "(defn reader-conditional [form splicing?] {:clove/type :ReaderConditional :form form :splicing? splicing?})\n"
    "(defn inst-ms [x] (if (inst? x) (:ms x) (throw (IllegalArgumentException. (str \"inst-ms: not an inst: \" (pr-str x)))))) (defn to-array-2d [coll] (mapv vec coll))\n"
    "(defn halt-when\n"
    "  ([pred] (halt-when pred nil))\n"
    "  ([pred retf]\n"
    "   (fn [rf]\n"
    "     (fn ([] (rf))\n"
    "       ([result] (if (and (map? result) (contains? result :clove/halt))\n"
    "                   (:clove/halt result) (rf result)))\n"
    "       ([result input]\n"
    "        (if (pred input)\n"
    "          (reduced {:clove/halt (if retf (retf (rf result) input) input)})\n"
    "          (rf result input)))))))\n"

    "(defn prn-str [& xs] (str (apply pr-str xs) \"\\n\"))\n"

    "(defn test [v] (if-let [f (:test (meta v))] (do (f) :ok) :no-test))\n"
    "(def char-name-string {}) (def char-escape-string {})\n"
    "(defn seq-to-map-for-destructuring [s] (if (map? s) s (apply hash-map s)))\n"
    "(defmacro when-some [bindings & body]\n"
    "  `(let [v# ~(second bindings)] (if (nil? v#) nil (let [~(first bindings) v#] ~@body))))\n"
    "(defmacro if-some\n"
    "  ([bindings then] `(if-some ~bindings ~then nil))\n"
    "  ([bindings then else]\n"
    "   `(let [v# ~(second bindings)] (if (nil? v#) ~else (let [~(first bindings) v#] ~then)))))\n"
    "(defn ->Eduction [xform coll] (sequence xform coll))\n"

    "(defn str/triml [s]\n"
    "  (let [n (count s)] (loop [i 0] (if (and (< i n) (str/blank? (subs s i (inc i)))) (recur (inc i)) (subs s i)))))\n"
    "(defn str/trimr [s]\n"
    "  (loop [i (count s)] (if (and (pos? i) (str/blank? (subs s (dec i) i))) (recur (dec i)) (subs s 0 i))))\n"
    "(defn str/trim-newline [s]\n"
    "  (loop [i (count s)] (if (and (pos? i) (contains? #{\"\\n\" \"\\r\"} (subs s (dec i) i))) (recur (dec i)) (subs s 0 i))))\n"
    "(defn str/capitalize [s]\n"
    "  (if (< (count s) 1) s (str (str/upper-case (subs s 0 1)) (str/lower-case (subs s 1)))))\n"
    "(defn str/reverse [s] (apply str (reverse (seq s))))\n"
    "(defn str/last-index-of [s x]\n"
    "  (let [sub (str x)]\n"
    "    (loop [i (- (count s) (count sub))]\n"
    "      (cond (neg? i) nil\n"
    "            (= (subs s i (+ i (count sub))) sub) i\n"
    "            :else (recur (dec i))))))\n"
    "(defn str/escape [s cmap] (apply str (map (fn [c] (or (get cmap c) c)) (seq s))))\n"
    "(defn str/re-quote-replacement [s] (str/replace (str/replace s \"\\\\\" \"\\\\\\\\\") \"$\" \"\\\\$\"))\n"
    /* clojure.string/foo resolves to clove's str/foo (same for set/walk) */
    "(clove/alias* \"clojure.string\" \"str\")\n"
    /* These THROW NumberFormatException on junk (parse-long is the one that
       returns nil), and Integer/parseInt also on values outside the int range. */
    "(defn clove/nfe [s] (throw (NumberFormatException. (str \"For input string: \\\"\" s \"\\\"\"))))\n"
    "(defn Long/parseLong\n"
    "  ([s] (or (when (string? s) (parse-long s)) (clove/nfe s)))\n"
    "  ([s radix]\n"
    "   (when-not (string? s) (clove/nfe s))\n"
    "   (let [neg (str/starts-with? s \"-\")\n"
    "         digits (if (or neg (str/starts-with? s \"+\")) (subs s 1) s)\n"
    "         _ (when (= digits \"\") (clove/nfe s))\n"
    "         n (reduce (fn [acc c]\n"
    "                     (let [d (Character/digit c radix)]\n"
    "                       (when (neg? d) (clove/nfe s))\n"
    "                       (+ (* acc radix) d)))\n"
    "                   0 (seq digits))]\n"
    "     (if neg (- n) n))))\n"
    "(defn Integer/parseInt [s & radix]\n"
    "  (let [n (apply Long/parseLong s radix)]\n"
    "    (if (<= -2147483648 n 2147483647) n (clove/nfe s))))\n"
    /* toString/radix is SIGNED (Java prefixes '-'); toBinaryString is UNSIGNED
     * (Java renders the raw two's-complement word). They are different
     * functions and one cannot be defined as the other. Digits are accumulated
     * on the NEGATIVE side so Long/MIN_VALUE works -- negating it overflows. */
    "(defn Integer/toString\n"
    "  ([n] (str n))\n"
    "  ([n radix]\n"
    "   (if (zero? n) \"0\"\n"
    "       (let [neg (neg? n)]\n"
    "         (loop [n (if neg n (- n)) acc \"\"]\n"
    "           (if (zero? n) (if neg (str \"-\" acc) acc)\n"
    "               (recur (quot n radix)\n"
    "                      (str (get clove/digit-chars (- (rem n radix))) acc))))))))\n"
    "(def Long/toString Integer/toString)\n"
    /* Unsigned: shift in with >>> so the sign bit is data, not sign. 64-bit for
     * Long, masked to 32 for Integer -- Java's take an int and a long. */
    "(defn Long/toBinaryString [n]\n"
    "  (if (zero? n) \"0\"\n"
    "      (loop [n n acc \"\"]\n"
    "        (if (zero? n) acc\n"
    "            (recur (unsigned-bit-shift-right n 1)\n"
    "                   (str (get clove/digit-chars (bit-and n 1)) acc))))))\n"
    "(defn Integer/toBinaryString [n] (Long/toBinaryString (bit-and n 4294967295)))\n"
    /* mutable arrays, as transient vectors (assoc! mutates in place) */
    /* int-array/long-array/byte-array are C natives (flat int64 buffers) */

    /* Object arrays default to nil (not 0 like int arrays) — DataScript relies on
       (when-some [x (aget arr i)] ..) skipping unfilled slots. */
    "(defn object-array [x] (transient (vec (if (int? x) (repeat x nil) x))))\n"
    "(defn LazilyPersistentVector/createOwning [oa] (vec oa))\n"
    "(defn PersistentArrayMap/createWithCheck [arr]\n"
    "  (let [v (vec arr) m (apply hash-map v)]\n"
    "    (when-not (= (* 2 (count m)) (count v)) (throw (IllegalArgumentException. \"Duplicate key\")))\n"
    "    m))\n"
    /* java.util.HashMap: a mutable map as an atom holding a persistent map */
    "(defn .put [hm k v] (swap! hm assoc k v) v)\n"
    /* aget/aset/alength are C natives (IARRAY fast path, legacy fallback) */

    /* remaining array constructors / ops as transient (mutable) arrays */
    "(def float-array double-array) (def short-array int-array)\n"
    "(defn aset-int [a i v] (aset a i v)) (defn aset-long [a i v] (aset a i v))\n"
    "(defn aset-double [a i v] (aset a i v)) (defn aset-float [a i v] (aset a i v))\n"
    "(defn aset-boolean [a i v] (aset a i v)) (defn aset-byte [a i v] (aset a i v))\n"
    "(defn aset-char [a i v] (aset a i v)) (defn aset-short [a i v] (aset a i v))\n"
    /* image-writing stubs: visualization code runs, no PNGs produced */
    "(def BufferedImage/TYPE_3BYTE_BGR 5)\n"
    "(def BufferedImage/TYPE_INT_RGB 1)\n"
    "(defn BufferedImage. [w h type] (atom {:w w :h h}))\n"
    "(defn .setRGB [img x y rgb] nil)\n"
    "(defn .getRGB [& _] 0)\n"          /* (.getRGB color) and (.getRGB img x y) */
    "(defn java.awt.Color. [& _] 0)\n"
    "(def java.awt.Color/WHITE 0) (def java.awt.Color/BLACK 0)\n"
    "(def java.awt.Color/RED 0) (def java.awt.Color/GREEN 0)\n"
    "(def java.awt.Color/BLUE 0) (def java.awt.Color/GRAY 0)\n"
    "(def java.awt.Color/YELLOW 0) (def java.awt.Color/ORANGE 0)\n"
    /* host-class stubs so libraries that extend protocols to / dispatch on JVM
       classes load (clove never has instances of them; each resolves to a
       distinct keyword token). Mainly for tools.reader's java.io.* readers. */
    "(def java.io.PushbackReader :java.io.PushbackReader)\n"
    "(def java.io.Reader :java.io.Reader)\n"
    "(def java.io.Writer :java.io.Writer)\n"
    "(def java.io.InputStream :java.io.InputStream)\n"
    "(def java.io.BufferedReader :java.io.BufferedReader)\n"
    "(def clojure.lang.LineNumberingPushbackReader :clojure.lang.LineNumberingPushbackReader)\n"
    /* map host classes to clove's actual type-keyword dispatch values so a
       protocol extension to e.g. String actually fires for clove strings, and
       Object becomes the multimethod :default catch-all. */
    "(def Object :default) (def java.lang.Object :default) (def clojure.lang.Object :default)\n"
    "(def String :string) (def CharSequence :string)\n"
    "(def Character :char) (def Boolean :bool) (def Number :int)\n"
    "(def Long :int) (def Integer :int) (def Double :double)\n"
    "(def Float :double) (def Byte :int) (def Short :int) (def Number :number)\n"
    "(def Keyword :keyword) (def Symbol :symbol) (def String :string) (def Boolean :bool) (def Character :char)\n"
    "(def BigInt :bigint) (def BigInteger :bigint) (def BigDecimal :BigDecimal) (def Ratio :ratio)\n"
    /* host exception/error classes (catch dispatch values, sci class tables) */
    "(def Exception :Exception) (def Throwable :Throwable) (def Error :Error)\n"
    "(def RuntimeException :RuntimeException) (def AssertionError :AssertionError)\n"
    "(def IllegalArgumentException :IllegalArgumentException)\n"
    "(def IllegalStateException :IllegalStateException)\n"
    "(def NullPointerException :NullPointerException)\n"
    "(def ArithmeticException :ArithmeticException)\n"
    "(def ClassCastException :ClassCastException)\n"
    "(def IndexOutOfBoundsException :IndexOutOfBoundsException)\n"
    "(def NumberFormatException :NumberFormatException)\n"
    "(def UnsupportedOperationException :UnsupportedOperationException)\n"
    "(def ClassNotFoundException :ClassNotFoundException)\n"
    "(def StackOverflowError :StackOverflowError)\n"
    "(def ExceptionInfo :ExceptionInfo) (def clojure.lang.ExceptionInfo :ExceptionInfo)\n"
    "(def IExceptionInfo :IExceptionInfo) (def clojure.lang.IExceptionInfo :IExceptionInfo)\n"
    "(def java.lang.Exception :Exception) (def java.lang.Throwable :Throwable) (def java.lang.Error :Error)\n"
    "(def java.lang.RuntimeException :RuntimeException) (def java.lang.AssertionError :AssertionError)\n"
    "(def java.lang.IllegalArgumentException :IllegalArgumentException)\n"
    "(def java.lang.IllegalStateException :IllegalStateException)\n"
    "(def java.lang.ArithmeticException :ArithmeticException)\n"
    "(def java.lang.NumberFormatException :NumberFormatException)\n"
    "(def java.lang.IndexOutOfBoundsException :IndexOutOfBoundsException)\n"
    "(def java.lang.UnsupportedOperationException :UnsupportedOperationException)\n"
    "(def java.lang.InterruptedException :InterruptedException)\n"
    /* date/uuid host classes (#inst/#uuid data-reader setup) — inert stubs */
    "(defn java.text.SimpleDateFormat. [& _] (atom nil))\n"
    "(defn java.util.GregorianCalendar. [& _] (atom nil))\n"
    "(defn .setTimeZone [& _] nil)\n"
    "(defn .setCalendar [& _] nil)\n"
    "(defn java.util.TimeZone/getTimeZone [_] nil)\n"
    "(defn java.util.UUID. [& _] \"00000000-0000-0000-0000-000000000000\")\n"
    "(defn ImageIO/write [img fmt file] true)\n"
    /* :paths from a project's deps.edn / bb.edn feed *load-path*, so the SAME
       config that drives clj and bb also tells clove where to find code. Walk
       UP from the cwd to the nearest dir holding deps.edn/bb.edn (like clj/bb
       find the project root), resolving its :paths relative to that dir. Only
       :paths is honoured — clove has no Maven/git resolver, so :deps, :tasks,
       :aliases are ignored. Read errors degrade to nil (no paths). */
    /* &env compat shim: clove doesn't pass a per-expansion macro environment,
       but portable libraries reference &env to detect cljs-vs-clj at expansion
       time (macrovich: (:ns &env) is truthy on cljs). A global empty map makes
       those macros take the clj branch — which is what clove wants. Not a real
       lexical &env (it has no locals); enough for the common pattern. */
    "(def &env {})\n"
    /* runtime version vars some libraries (tools.reader) gate features on */
    "(def *clojure-version* {:major 1 :minor 11 :incremental 0 :qualifier nil})\n"
    "(defn clojure-version [] \"1.11.0\")\n"
    /* standard clojure.core dynamic vars libraries reference (clove's printer /
       reader don't consult most of these; they exist so code that names them
       loads and can rebind them) */
    "(def *unchecked-math* false) (def *warn-on-reflection* false)\n"
    "(def *print-length* nil) (def *print-level* nil) (def *print-meta* false)\n"
    "(def *print-readably* true) (def *read-eval* true) (def *flush-on-newline* true)\n"
    "(def *assert* true) (def *data-readers* {}) (def *default-data-reader-fn* nil)\n"
    "(def *math-context* nil) (def *file* \"NO_SOURCE_PATH\") (def *command-line-args* nil)\n"
    "(def *ns* nil) (def *e nil) (def *1 nil) (def *2 nil) (def *3 nil)\n"
    /* print/println/pr/prn write to the current value of the *out* var. The
       default sentinels route to the real streams; bind it to a (StringWriter.)
       to capture (with-out-str), or to the *err* sentinel to reach stderr. */
    "(def ^:dynamic *out* :clove/stdout) (def ^:dynamic *err* :clove/stderr)\n"
    "(defmacro with-out-str [& body] `(let [s# (StringWriter.)] (binding [*out* s#] ~@body) (str s#)))\n"
    "(defmacro with-err-str [& body] `(let [s# (StringWriter.)] (binding [*err* s#] ~@body) (str s#)))\n"
    /* &form / &env: Clojure binds these in macro bodies (the call form + compile
       env). clove doesn't yet thread them, so a nil global keeps macros that only
       read them for metadata/cljs-detection working — nil &env is the clj path. */
    "(def &form nil) (def &env nil)\n"
    /* ns-name: with clove's flat namespaces, *ns* carries no Namespace object, so
       fall back to the namespace currently being loaded (meander's defsyntax). */
    "(defn ns-name [n] (symbol (let [s (str n)] (if (or (nil? n) (= \"\" s)) (clove/current-ns*) s))))\n"
    "(def *allow-unresolved-vars* false) (def *suppress-read* nil) (def *verbose-defrecords* false)\n"
    "(def *print-dup* false) (def *print-namespace-maps* true) (def *fn-loader* nil)\n"
    "(def *source-path* \"NO_SOURCE_FILE\") (def *use-context-classloader* true)\n"
    /* proxy: no JVM classes to subclass — stub to nil so (def x (proxy ..))
       loads (the object is unused unless its host methods are called). */
    /* proxy: clove has no host classes to subclass, so a proxy is a reify of
       its methods, each given the implicit `this` that proxy binds. Methods are
       (name [params] body..) or multi-arity (name ([ps] ..) ([ps] ..)); ctor
       args are dropped (there is no superclass constructor to run).
       A ThreadLocal proxy keeps the old model, an atom seeded from its
       (initialValue [] BODY), so .get/.set act on the atom. */
    "(defmacro proxy [supers _ctor & methods]\n"
    "  (if (some '#{ThreadLocal java.lang.ThreadLocal} supers)\n"
    "    (let [iv (some (fn [m] (when (= 'initialValue (first m)) m)) methods)]\n"
    "      (if iv `(atom ~(first (drop 2 iv))) `(atom nil)))\n"
    "    (let [arity (fn [nm ps body] (list* nm (vec (cons 'this ps)) body))]\n"
    "      `(reify ~@supers\n"
    "         ~@(mapcat (fn [[nm & more]]\n"
    "                     (if (vector? (first more))\n"
    "                       [(arity nm (first more) (rest more))]\n"
    "                       (map (fn [[ps & body]] (arity nm ps body)) more)))\n"
    "                   methods)))))\n"
    "(defn .get\n"
    "  ([x] (if (= :atom (type x)) (deref x) x))\n"   /* IDeref/future .get */
    "  ([m k] (get (if (= :atom (type m)) (deref m) m) k))\n"   /* incl. HashMap */
    "  ([m k d] (get (if (= :atom (type m)) (deref m) m) k d)))\n"
    /* clojure.lang.{Associative,Indexed,IDeref,Map} interop (sci.impl.faster) */
    "(defn .assoc [m k v] (assoc m k v))\n"
    "(defn .nth ([c i] (nth c i)) ([c i d] (nth c i d)))\n"
    "(defn .count [c] (count c))\n"
    "(defn .seq [c] (seq c))\n"
    "(defn .hashCode [x] (hash x))\n"
    "(defn .equals [a b] (= a b))\n"
    "(defn .valAt ([m k] (get m k)) ([m k d] (get m k d)))\n"
    "(defn .deref [r] (deref r))\n"
    "(defn .idx [x] (:idx x))\n"   /* BindingNode field via (.idx node) in :clj */
    "(defn .containsKey [m k] (contains? (if (= (type m) :atom) (deref m) m) k))\n"
    "(defn .set [x v] (when (= :atom (type x)) (reset! x v)) nil)\n"
    "(defn .remove [& _] nil)\n"
    /* exception accessors (clove errors carry :message/:data; ex-* read them) */
    "(defn .getMessage [e] (or (ex-message e) (when (map? e) (:message e)) (str e)))\n"
    "(defn .getLocalizedMessage [e] (.getMessage e))\n"
    "(defn .getCause [e] (when (map? e) (:cause e)))\n"
    "(defn .getData [e] (ex-data e))\n"
    "(defn .getStackTrace [_] [])\n"

    /* (Object.) is used as a unique sentinel; a fresh atom is a clean identity
       object that never equals read data. */
    "(defn Object. [] (atom nil))\n"
    /* #'x => (var x) => a Var (IFn + IDeref, carries {:name :ns} metadata).
       resolve/ns-resolve/requiring-resolve return a Var too (Clojure semantics);
       a Var calls its value in call position and @-derefs to it, so most uses
       work unchanged while reflective code (import-def) can read :name. */
    "(defmacro var [s] `(clove/resolve-var '~s))\n"
    "(defn resolve ([sym] (clove/resolve-var sym)) ([_ns sym] (clove/resolve-var sym)))\n"
    /* The namespace-object layer: clove has no Namespace type — a namespace IS
       its symbol (*ns*, find-ns, all-ns all deal in symbols), which covers the
       idioms real code uses: (str *ns*), (ns-name *ns*), (in-ns 'x), ns-publics. */
    "(defn all-ns [] (map symbol (clove/namespaces*)))\n"
    "(defn find-ns [n] (let [s (symbol (str n))] (when (some #(= % s) (all-ns)) s)))\n"
    "(defn the-ns [n] (or (find-ns n) (throw (ex-info (str \"No namespace: \" n \" found\") {:ns n}))))\n"
    "(defn create-ns [n] (clove/create-ns* (str n)) (symbol (str n)))\n"
    "(defn in-ns [n] (clove/in-ns* (str n)) (symbol (str n)))\n"
    "(defn ns-resolve [n s]\n"
    "  (or (and (nil? (namespace s)) (clove/resolve-var (str (ns-name (the-ns n)) \"/\" (name s))))\n"
    "      (resolve s)))\n"
    "(defn requiring-resolve [sym] (clove/resolve-var sym))\n"
    "(defn ns-interns [n] (let [ns (str (ns-name (the-ns n)))]\n"
    "  (into {} (map (fn [nm] [(symbol nm) (clove/resolve-var (str ns \"/\" nm))])\n"
    "                (clove/ns-interns* ns)))))\n"
    "(defn ns-publics [n] (let [ns (str (ns-name (the-ns n)))]\n"
    "  (into {} (map (fn [nm] [(symbol nm) (clove/resolve-var (str ns \"/\" nm))])\n"
    "                (clove/ns-publics* ns)))))\n"
    /* flat-global approximation: a namespace's own interns (no core/refer maps) */
    "(defn ns-map [n] (ns-interns n))\n"
    "(defn ns-aliases [n]\n"
    "  (into {} (map (fn [[a t]] [(symbol a) (symbol t)])\n"
    "                (clove/ns-aliases* (str (ns-name (the-ns n)))))))\n"
    "(defn alias [a ns-sym] (clove/alias* (str a) (str ns-sym)))\n"
    "(defn var? [x] (= (type x) :var))\n"
    "(defn find-var [sym] (clove/resolve-var sym))\n"
    "(defn alter-var-root [v f & args] (clove/set-var! v (apply f (deref v) args)))\n"
    /* push-/pop-/get-thread-bindings and with-bindings* are natives on the
       same frames as binding (see dyn_run) */
    "(defmacro with-bindings [m & body] `(with-bindings* ~m (fn [] ~@body)))\n"
    "(defn bound-fn* [f]\n"
    "  (let [b (get-thread-bindings)] (if (seq b) (fn [& a] (apply with-bindings* b f a)) f)))\n"
    "(defmacro bound-fn [& fntail] `(bound-fn* (fn ~@fntail)))\n"
    /* alter-meta!/reset-meta!: a deftype with a mutable :meta field (e.g. SCI's
       Var/Namespace) keeps its metadata in a :meta atom — mutate that. */
    "(defn alter-meta! [r f & args]\n"
    "  (if (var? r) (clove/var-meta! r (apply f (meta r) args))\n"
    "    (do (when (= :atom (type (:meta r))) (swap! (:meta r) (fn [m] (apply f m args))))\n"
    "        (when (= :atom (type (:meta r))) (deref (:meta r))))))\n"
    "(defn reset-meta! [r m] (if (var? r) (clove/var-meta! r m) (do (when (= :atom (type (:meta r))) (reset! (:meta r) m)) m)))\n"
    /* ad-hoc hierarchies: clove multimethods don't use them, so these are inert */
    /* derive/underive/isa?/parents/ancestors are real now — see above */
    "(defn make-hierarchy [] {})\n"
    "(defn ident? [x] (or (symbol? x) (keyword? x)))\n"
    "(defn namespace [x]\n"
    "  (let [s (if (keyword? x) (subs (str x) 1) (str x))\n"
    "        i (str/index-of s \"/\")]\n"
    "    (when (and i (pos? i)) (subs s 0 i))))\n"
    "(defn qualified-symbol? [x] (and (symbol? x) (str/includes? (str x) \"/\")))\n"
    "(defn simple-symbol? [x] (and (symbol? x) (not (str/includes? (str x) \"/\"))))\n"
    "(defn qualified-keyword? [x] (and (keyword? x) (str/includes? (str x) \"/\")))\n"
    "(defn simple-keyword? [x] (and (keyword? x) (not (str/includes? (str x) \"/\"))))\n"
    "(defn qualified-ident? [x] (and (ident? x) (str/includes? (str x) \"/\")))\n"
    "(defn simple-ident? [x] (and (ident? x) (not (str/includes? (str x) \"/\"))))\n"
    "(def global-hierarchy (atom {}))\n"
    "(defn inspect \"Browse x in a full-screen terminal inspector (inspect.clj); returns the value last viewed.\"\n"
    "  [x] (require '[inspect]) (inspect/inspect x))\n"
    "(defn clove/edn-paths [f]\n"
    "  (try (let [m (read-string (slurp f))]\n"
    "         (when (and (map? m) (vector? (:paths m))) (:paths m)))\n"
    "       (catch Exception e nil)))\n"
    "(defn clove/project-paths []\n"
    "  (loop [pre \"\"]\n"                       /* "" -> "../" -> "../../" ... */
    "    (let [ps (mapcat (fn [n] (clove/edn-paths (str pre n))) [\"clove.edn\" \"deps.edn\" \"bb.edn\"])]\n"
    "      (cond\n"
    "        (seq ps) (map (fn [p] (str pre p)) ps)\n"   /* resolve to the config's dir */
    "        (> (count pre) 60) nil\n"            /* stop after ~20 levels */
    "        :else (recur (str pre \"../\"))))))\n"
    "(def *load-path*\n"
    "  (vec (distinct (concat [\".\"]\n"
    "                         (clove/project-paths)\n"
    "                         [\"vendor\"]\n"
    "                         (when-let [p (clove/env* \"CLOVE_PATH\")]\n"
    "                           (str/split p \":\"))\n"
    /* exe-relative share dir first (works under any install PREFIX), then the
       compile-time one as a fallback */
    "                         (when-let [d (clove/exe-dir*)] [d (str d \"/vendor\")])\n"
    "                         (when-let [d (clove/exe-sharedir*)] [d (str d \"/vendor\")])\n"
    "                         [(clove/sharedir*) (str (clove/sharedir*) \"/vendor\")]))))\n"
    "(def clove/loaded-namespaces (atom #{}))\n"
    "(defn clove/spec-opt [spec k]\n"
    "  (loop [s (seq (rest spec))]\n"
    "    (cond (nil? s) nil\n"
    "          (= k (first s)) (second s)\n"
    "          :else (recur (nnext s)))))\n"
    /* (:import clojure.lang.Foo (java.io Bar Baz)) — bind each short class name
       to a keyword token so code that names the class loads. clove has no real
       classes; the value just needs to be a stable, distinct placeholder. */
    /* well-known host scalar classes map to clove's OWN type keywords, so a
       (defmethod f [Keyword] ..) dispatches on the same value (type x) yields —
       this is what makes Emmy's generic-op derivative dispatch (g/add :dfdx) hit. */
    "(def clove/class->kind {\"Keyword\" :keyword \"Symbol\" :symbol \"String\" :string\n"
    "  \"Long\" :int \"Integer\" :int \"BigInt\" :bigint \"BigInteger\" :bigint \"Ratio\" :ratio\n"
    "  \"Double\" :double \"Float\" :double \"Number\" :number \"Boolean\" :bool \"Character\" :char\n"
    /* all the host fn classes collapse to clove's single :fn type, so an
       (extend-type MultiFn ..) etc. applies to every clove function */
    "  \"AFunction\" :fn \"Fn\" :fn \"RestFn\" :fn \"MultiFn\" :fn \"IFn\" :fn \"AFn\" :fn\n"
    "  \"Var\" :var})\n"
    /* a deftype must NOT derive from these — they're clove's own native-value
       kinds (and the multimethod :default / nil). Object resolves to :default,
       so without this every deftype would become isa? :default. */
    "(def clove/no-derive-kinds (conj (set (vals clove/class->kind)) :default :nil))\n"
    /* bind the FULLY-QUALIFIED host class names too, so (extend-type
       clojure.lang.Fn ..) — written without an import — resolves like the short
       name does (core.logic extends clojure.lang.Fn for its delayed streams). */
    "(doseq [[c k] clove/class->kind]\n"
    "  (eval (list 'def (symbol (str \"clojure.lang.\" c)) k))\n"
    "  (eval (list 'def (symbol (str \"java.lang.\" c)) k)))\n"
    "(defn clove/import-one [spec]\n"
    "  (when spec\n"
    "  (if (or (list? spec) (vector? spec) (seq? spec))\n"
    /* a deftype/record imported from another clove namespace resolves to its REAL
       type tag (datascript.parser/BindScalar -> :BindScalar), not a fabricated
       :pkg.Class keyword — otherwise extend-type/instance? key the wrong value. */
    "    (let [pkg (str (first spec))]\n"
    "      (doseq [c (rest spec)]\n"
    "        (eval (list 'def (symbol (str c)) (or (clove/class->kind (str c))\n"
    "                                              (clove/resolve-maybe (str pkg \"/\" c))\n"
    "                                              (keyword (str pkg \".\" c)))))))\n"
    "    (let [s (str spec) short (last (str/split s #\"\\.\"))]\n"
    "      (eval (list 'def (symbol short) (or (clove/class->kind short)\n"
    "                                          (clove/resolve-maybe s) (keyword s))))))))\n"
    "(def clove/jvm-bundled-ns\n"
    "  (set (map (fn [n] (str \"clojure.\" n))\n"
    "            '(core.protocols core.reducers core.server core.specs.alpha inspector instant java.browse\n"
    "              java.browse.ui java.javadoc java.process main parallel reflect repl repl.deps spec.alpha\n"
    "              spec.gen.alpha template test.junit test.tap tools.deps.interop uuid xml))))\n"
    "(defn clove/require-one [spec]\n"
    "  (when spec\n"   /* a #?(:cljs ..)-only spec reads as nil under clove */
    "  (let [nsname (if (vector? spec) (first spec) spec)]\n"
    "    (when-let [a (and (vector? spec) (clove/spec-opt spec :as))]\n"
    "      (clove/alias* (str a) (str nsname)))\n"
    "    (when-not (contains? @clove/loaded-namespaces nsname)\n"
    "      (let [rel (str/replace (str/replace (str nsname) \"-\" \"_\") \".\" \"/\")\n"
    "            paths (mapcat (fn [d] [(str d \"/\" rel \".clj\")\n"
    "                                   (str d \"/\" rel \".cljc\")])\n"
    "                          *load-path*)\n"
    "            hit (some (fn [p] (try (do (slurp p) p) (catch Exception e nil)))\n"
    "                      paths)]\n"
    "        (if hit\n"
    "          (do (swap! clove/loaded-namespaces conj nsname)\n"
    "              (let [old (clove/in-ns* (str nsname))]\n"
    "                (try (load-file hit)\n"
    "                     (finally (clove/in-ns* old)))))\n"
    /* no file found: fine when it is native (clojure.core, an interned ns) */
    "          (when (and (not= (str nsname) \"clojure.core\")\n"
    "                     (empty? (clove/ns-publics* (str nsname))))\n"
    "            (let [msg (str \"could not locate namespace \" nsname \" on the load path (searched \"\n"
    "                           (str/join \" \" *load-path*) \")\")]\n"
    /* namespaces every JVM Clojure has: their fns may be natives here, so warn */
    "              (if (contains? clove/jvm-bundled-ns (str nsname))\n"
    "                (binding [*out* *err*] (println (str \"WARNING: \" msg)))\n"
    "                (throw (clove/ex-typed* :FileNotFoundException (ex-info msg {})))))))))\n"
    "    (when-let [refers (and (vector? spec) (clove/spec-opt spec :refer))]\n"
    "      (let [cur (clove/current-ns*)]\n"
    "        (doseq [r (if (= refers :all) (map symbol (clove/ns-publics* (str nsname))) refers)]\n"
    /* inside a ns, alias to the source global (shared identity for dynamic
       vars); at top level (no ns), fall back to a value copy */
    "          (if (seq cur)\n"
    "            (clove/refer* (str cur \"/\" r) (str nsname \"/\" r))\n"
    "            (eval (list 'def r (symbol (str nsname \"/\" r)))))))))))\n"
    "(defmacro require [& specs]\n"
    "  `(do ~@(map (fn [s] `(clove/require-one ~s)) specs) nil))\n"
    "(defn clove/use-one [spec]\n"
    "  (let [nsname (if (vector? spec) (first spec) spec)]\n"
    "    (clove/require-one nsname)\n"
    "    (doseq [r (clove/ns-publics* (str nsname))]\n"
    "      (eval (list 'def (symbol r) (symbol (str nsname \"/\" r)))))))\n"
    /* (use judge) / (use 'judge) / (use [judge ...]) — require then refer ALL
       public names. Strips a leading quote so bare and quoted specs both work. */
    "(defmacro use [& specs]\n"
    "  `(do ~@(map (fn [s]\n"
    "                (let [s (if (and (seq? s) (= (first s) (quote quote))) (second s) s)]\n"
    "                  `(clove/use-one (quote ~s))))\n"
    "              specs)\n"
    "       nil))\n"
    "(defmacro declare [& names]\n"
    /* defonce, NOT def: Clojure's declare never overwrites a bound var —
       core.match forward-declares vector-pattern AFTER defining it, and a
       plain (def n nil) silently clobbered the fn. */
    "  `(do ~@(map (fn [n] `(defonce ~n nil)) names)))\n"
    "(defn boolean [x] (if x true false))\n"
    "(defn true? [x] (= x true))\n"
    "(defn false? [x] (= x false))\n"
    /* lazy, so (first (map-indexed f (iterate ...))) terminates */
    "(defn clove/map-indexed-step [f i coll]\n"
    "  (lazy-seq (when-let [s (seq coll)]\n"
    "              (cons (f i (first s)) (clove/map-indexed-step f (inc i) (rest s))))))\n"
    "(defn map-indexed [f coll] (clove/map-indexed-step f 0 coll))\n"
    "(defn keep-indexed [f coll] (filter some? (map-indexed f coll)))\n"

    "(defn zipmap [ks vs]\n"
    "  (loop [k (seq ks) v (seq vs) m (transient {})]\n"
    "    (if (and k v)\n"
    "      (recur (next k) (next v) (assoc! m (first k) (first v)))\n"
    "      (persistent! m))))\n"
    "(defn merge-with [f & ms]\n"
    "  (when (some identity ms)\n"
    "    (reduce (fn [acc m]\n"
    "              (reduce (fn [a [k v]]\n"
    "                        (if (contains? a k)\n"
    "                          (assoc a k (f (get a k) v))\n"
    "                          (assoc a k v)))\n"
    "                      (or acc {}) (seq m)))\n"
    "            ms)))\n"
    "(defn reduce-kv [f init m]\n"
    "  (if (map? m)\n"
    "    (reduce (fn [acc [k v]] (f acc k v)) init (seq m))\n"
    "    (let [n (count m)]\n"            /* vectors/indexed: keys are indices */
    "      (loop [i 0 acc init]\n"
    "        (cond (reduced? acc) (unreduced acc)\n"
    "              (< i n) (recur (inc i) (f acc i (nth m i)))\n"
    "              :else acc)))))\n"
    "(defmacro doto [x & forms]\n"
    "  (let [g (gensym \"doto\")]\n"
    "    `(let [~g ~x]\n"
    "       ~@(map (fn [f]\n"
    "                (if (list? f)\n"
    "                  (concat (list (first f) g) (rest f))\n"
    "                  (list f g)))\n"
    "              forms)\n"
    "       ~g)))\n"
    "(defmacro letfn [fnspecs & body]\n"
    "  `(letfn* [~@(mapcat (fn [spec] (list (first spec) (cons 'fn (rest spec))))\n"
    "                   fnspecs)]\n"
    "     ~@body))\n"
    "(defmacro condp [pred expr & clauses]\n"
    "  (let [p (gensym \"p\") e (gensym \"e\")\n"
    "        emit (fn emit [cs]\n"
    "               (cond\n"
    "                 (empty? cs) (list 'throw (list 'IllegalArgumentException.\n"
    "                                                (list 'str \"No matching clause: \" e)))\n"
    "                 (empty? (rest cs)) (first cs)\n"
    "                 (= :>> (second cs))\n"
    "                 (let [r (gensym \"r\")]\n"
    "                   (list 'let [r (list p (first cs) e)]\n"
    "                         (list 'if r (list (nth cs 2) r) (emit (drop 3 cs)))))\n"
    "                 :else (list 'if (list p (first cs) e) (second cs) (emit (drop 2 cs)))))]\n"
    "    (list 'let [p pred e expr] (emit clauses))))\n"
    /* clojure.core.match subset: match a value against vector patterns. A symbol
       binds (a bare _ is a wildcard), a keyword/number/etc. compares by =, and a
       vector pattern recurses element-wise. Enough for Emmy's arity combination. */
    "(defn clove/match-compile [v pat]\n"
    "  (cond\n"
    "    (= pat '_) {:test true :binds []}\n"
    "    (symbol? pat) {:test true :binds [pat v]}\n"
    "    (vector? pat)\n"
    "      (let [subs (map-indexed (fn [i p] (clove/match-compile (list 'nth v i) p)) pat)]\n"
    "        {:test (apply list 'and (list 'sequential? v) (list '= (list 'count v) (count pat))\n"
    "                      (map :test subs))\n"
    "         :binds (vec (mapcat :binds subs))})\n"
    "    :else {:test (list '= v pat) :binds []}))\n"
    "(defmacro match [value & clauses]\n"
    "  (let [v (gensym \"mv\")]\n"
    "    (list 'let [v value]\n"
    "      (cons 'cond\n"
    "        (concat\n"
    "          (mapcat (fn [[pat res]]\n"
    "                    (let [c (clove/match-compile v pat)]\n"
    "                      [(:test c) (list 'let (:binds c) res)]))\n"
    "                  (partition 2 clauses))\n"
    "          (list :else (list 'throw (list 'ex-info \"no matching clause\" {}))))))))\n"
    "(defn rand-nth [coll] (nth (vec coll) (rand-int (count coll))))\n"
    "(defn max-key [f x & xs] (reduce (fn [a b] (if (> (f a) (f b)) a b)) x xs))\n"
    "(defn min-key [f x & xs] (reduce (fn [a b] (if (< (f a) (f b)) a b)) x xs))\n"
    /* preserve the first set's type (e.g. a sorted-set stays sorted): seed from
       s1 and conj/disj, never rebuild a plain hash-set */
    "(defn set/union\n"
    "  ([] #{})\n"
    "  ([s1] s1)\n"
    "  ([s1 & ss] (reduce (fn [a s] (reduce conj a (seq s))) s1 ss)))\n"
    "(defn set/intersection [s1 & ss]\n"
    "  (reduce (fn [a s] (reduce (fn [r x] (if (contains? s x) r (disj r x))) a (seq a))) s1 ss))\n"
    "(defn set/difference [s1 & ss]\n"
    "  (reduce (fn [a s] (reduce disj a (seq s))) s1 ss))\n"
    "(defmacro some-> [expr & forms]\n"
    "  (if (empty? forms)\n"
    "    expr\n"
    "    (let [g (gensym \"t\")]\n"
    "      `(some-> (let [~g ~expr] (if (nil? ~g) nil (-> ~g ~(first forms))))\n"
    "               ~@(rest forms)))))\n"
    "(defmacro some->> [expr & forms]\n"
    "  (if (empty? forms)\n"
    "    expr\n"
    "    (let [g (gensym \"t\")]\n"
    "      `(some->> (let [~g ~expr] (if (nil? ~g) nil (->> ~g ~(first forms))))\n"
    "                ~@(rest forms)))))\n"
    "(defmacro cond-> [expr & clauses]\n"
    "  (if (empty? clauses)\n"
    "    expr\n"
    "    `(cond-> (if ~(first clauses) (-> ~expr ~(second clauses)) ~expr)\n"
    "             ~@(drop 2 clauses))))\n"
    "(defmacro cond->> [expr & clauses]\n"
    "  (if (empty? clauses)\n"
    "    expr\n"
    "    `(cond->> (if ~(first clauses) (->> ~expr ~(second clauses)) ~expr)\n"
    "              ~@(drop 2 clauses))))\n"
    "(defmacro as-> [expr name & forms]\n"
    "  `(let [~name ~expr ~@(mapcat (fn [f] (list name f)) forms)] ~name))\n"
    "(defn not-empty [coll] (if (empty? coll) nil coll))\n"
    /* fully realize a lazy seq (for side effects): walk the spine, forcing
       each element. doall returns the (now realized) seq; dorun returns nil. */
    "(defn dorun [coll] (loop [s (seq coll)] (when s (recur (next s)))))\n"
    "(defn doall\n"
    "  ([coll] (dorun coll) coll)\n"
    "  ([n coll] (loop [k n s (seq coll)] (when (and s (pos? k)) (recur (dec k) (next s)))) coll))\n"
    "(defn flatten [coll]\n"  /* sequential?: lazy sub-seqs flatten too */
    "  (filter (complement sequential?) (rest (tree-seq sequential? seq coll))))\n"
    "(defn fnil\n"
    "  ([f x]\n"
    "   (fn ([a] (f (if (nil? a) x a)))\n"
    "       ([a b] (f (if (nil? a) x a) b))\n"
    "       ([a b c] (f (if (nil? a) x a) b c))\n"
    "       ([a b c & ds] (apply f (if (nil? a) x a) b c ds))))\n"
    "  ([f x y]\n"
    "   (fn ([a b] (f (if (nil? a) x a) (if (nil? b) y b)))\n"
    "       ([a b c] (f (if (nil? a) x a) (if (nil? b) y b) c))\n"
    "       ([a b c & ds] (apply f (if (nil? a) x a) (if (nil? b) y b) c ds))))\n"
    "  ([f x y z]\n"
    "   (fn ([a b] (f (if (nil? a) x a) (if (nil? b) y b)))\n"
    "       ([a b c] (f (if (nil? a) x a) (if (nil? b) y b) (if (nil? c) z c)))\n"
    "       ([a b c & ds] (apply f (if (nil? a) x a) (if (nil? b) y b) (if (nil? c) z c) ds)))))\n"
    "(defn ifn? [x] (or (fn? x) (keyword? x) (symbol? x) (map? x) (set? x) (vector? x)))\n"
    /* var? is a real predicate now (see CLOVE_VAR / resolve-var above) */
    /* java.util.Iterator over any seqable, as a seq cursor in an atom */
    "(defn .iterator [coll] (atom (seq coll)))\n"
    "(defn .hasNext [it] (boolean (seq (deref it))))\n"
    /* .next is overloaded: a mutable iterator (an atom cursor) advances and
       returns its head; on a seq/list it's clojure.lang.ISeq.next (DataScript's
       (.next xs)). Dispatch on whether the arg is the atom cursor. */
    "(defn .next [it] (if (identical? (type it) :atom)\n"
    "                   (let [s (seq (deref it))] (reset! it (rest s)) (first s))\n"
    "                   (next it)))\n"
    "(defn .cons [xs x] (cons x xs))\n"   /* clojure.lang.ISeq.cons */
    /* trampoline: call f; while it returns a fn, keep calling it (stack-safe
     * via recur). Clojure's idiom for mutual recursion without proper TCO. */
    "(defn trampoline\n"
    "  ([f] (let [r (f)] (if (fn? r) (recur r) r)))\n"
    "  ([f & args] (trampoline (fn [] (apply f args)))))\n"
    "(defmacro assert\n"
    "  ([x] `(when-not ~x\n"
    "          (throw (AssertionError. (str \"Assert failed: \" (pr-str '~x))))))\n"
    "  ([x msg] `(when-not ~x\n"
    "              (throw (AssertionError. (str \"Assert failed: \" ~msg \"\\n\" (pr-str '~x)))))))\n"
    /* ── doc / apropos: interactive documentation ──
     * Built-in/native docstrings live in the docs.clj battery (generated,
     * shipped in the share dir), lazily loaded on first use so scripts that
     * never call doc pay nothing. User defn/def docstrings are registered
     * eagerly by eval, so (doc my-fn) works even without the battery. */
    "(def clove/docs-loaded* (atom false))\n"
    "(defn clove/ensure-docs! []\n"
    "  (when-not @clove/docs-loaded*\n"
    "    (reset! clove/docs-loaded* true)\n"
    "    (try (load-file \"docs.clj\") (catch Exception e nil))))\n"
    "(defn clove/print-doc* [sym]\n"
    "  (clove/ensure-docs!)\n"
    "  (let [i (clove/doc-info* sym)]\n"
    "    (if (nil? i)\n"
    "      (println (str \"No doc or binding found for \" sym))\n"
    "      (do (println \"-------------------------\")\n"
    "          (println (:name i))\n"
    "          (when (seq (:arglists i)) (println (apply str (interpose \" \" (map pr-str (:arglists i))))))\n"
    "          (cond (:macro? i) (println \"macro\")\n"
    "                (:native? i) (println \"built-in (native)\"))\n"
    "          (println (if (:doc i) (str \"  \" (:doc i)) \"  (no docstring)\"))))\n"
    "    nil))\n"
    "(defmacro doc\n"
    "  \"Prints documentation for the var/binding named by symbol.\"\n"
    "  [n] (list 'clove/print-doc* (list 'quote n)))\n"
    "(defn clove/print-source* [sym]\n"
    "  (let [v (clove/resolve-maybe (str sym))\n"
    "        ars (and v (clove/fn-source* v))]\n"
    "    (if (nil? ars)\n"
    "      (println (str \"Source not available for \" sym\n"
    "                    (if v \" (built-in)\" \" (not found)\")))\n"
    "      (do (println (str \"(defn \" sym))\n"
    "          (run! (fn [a]\n"
    "                  (println (str \"  (\" (pr-str (vec (first a)))\n"
    "                                (apply str (map (fn [f] (str \" \" (pr-str f))) (rest a)))\n"
    "                                \")\")))\n"
    "                ars)\n"
    "          (println \")\")))\n"
    "    nil))\n"
    "(defmacro source\n"
    "  \"Prints the (re-read) source of a fn defined in this session/load.\"\n"
    "  [n] (list 'clove/print-source* (list 'quote n)))\n"
    "(defn apropos\n"
    "  \"All definitions whose name contains str-or-pattern, as sorted symbols.\"\n"
    "  [str-or-pattern]\n"
    "  (let [q (str str-or-pattern)]\n"
    "    (sort (map symbol (filter (fn [n] (str/includes? n q)) (clove/root-names*))))))\n"
    "(defn find-doc\n"
    "  \"Prints documentation for every definition whose name or docstring\\n  contains the string.\"\n"
    "  [s]\n"
    "  (clove/ensure-docs!)\n"
    "  (run! (fn [n] (clove/print-doc* (symbol n)))\n"
    "        (filter (fn [n] (let [i (clove/doc-info* (symbol n))]\n"
    "                          (or (str/includes? n s)\n"
    "                              (and (:doc i) (str/includes? (:doc i) s)))))\n"
    "                (sort (map str (clove/root-names*))))))\n"
    ;

/* Two optional layers sit beside this file: os.h (sockets, processes, the
 * shell, FFI) and compat.h (JVM host classes such as java.time and
 * java.util). The clove command has both; an embedder gets neither unless it
 * defines CLOVE_OS or CLOVE_COMPAT. */
#ifdef CLOVE_OS
#include "os.h"
#endif
#ifdef CLOVE_COMPAT
#include "compat.h"
#endif

#ifndef CLOVE_NO_MAIN   /* defined with the REPL */
static Clove *prim_repl_edit(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_repl_log(CloveEnv *env, Clove **argv, int nargs);
static Clove *prim_edit_mode(CloveEnv *env, Clove **argv, int nargs);
#endif

/* ───── Runtime init: native registration, later prelude tiers ────────── */

CloveEnv *clove_new_env(void) {
    if (!NIL) {
        gc_stress = getenv("CLOVE_GC_STRESS") != NULL;
        srand(rng_seed());
        vstack = xmalloc(sizeof(Clove *) * VSTACK_CAP);
        for (int64_t i = SMALLINT_MIN; i <= SMALLINT_MAX; i++) {
            smallints[i - SMALLINT_MIN].tag = CLOVE_INT;
            smallints[i - SMALLINT_MIN].gcmark = 1;  /* permanently marked */
            smallints[i - SMALLINT_MIN].as.i = i;
        }
        for (int i = 0; i < 256; i++) {
            smallchars[i].tag = CLOVE_CHAR;
            smallchars[i].gcmark = 1;             /* permanently marked */
            smallchars[i].as.chr = i;
        }
        NIL = alloc(CLOVE_NIL);
        /* Self-referential cons fields: walking off the end of any form
         * (e.g. (def) with no args) yields NIL instead of reading
         * uninitialized union bytes. Safety net, not license — special
         * forms still arity-check for decent error messages. */
        NIL->as.cons.head = NIL;
        NIL->as.cons.tail = NIL;
        TRUE = alloc(CLOVE_BOOL);  TRUE->as.b = true;
        FALSE = alloc(CLOVE_BOOL); FALSE->as.b = false;
        EMPTY = alloc(CLOVE_EMPTY);
        EMPTY->as.cons.head = NIL;   /* (first ()) => nil */
        EMPTY->as.cons.tail = EMPTY; /* (rest ())  => ()   */
        EMPTY_VEC = vec_cell(NULL, 0, 0, NULL, 0, NULL);
    }
    CloveEnv *e = env_new(NULL);
    if (!ridx_env) ridx_env = e;
    /* Register as a GC root immediately — everything defined below
     * (natives, prelude) is kept alive through this env. */
    if (gc_n_root_envs >= (int)(sizeof gc_root_envs / sizeof *gc_root_envs))
        clove_error("too many root environments");
    gc_root_envs[gc_n_root_envs++] = e;
    clove_define_native(e, "+",       prim_add);
    clove_define_native(e, "-",       prim_sub);
    clove_define_native(e, "*",       prim_mul);
    clove_define_native(e, "+'",      prim_addq);
    clove_define_native(e, "-'",      prim_subq);
    clove_define_native(e, "*'",      prim_mulq);
    clove_define_native(e, "unchecked-add",      prim_unchecked_add);
    clove_define_native(e, "unchecked-subtract", prim_unchecked_sub);
    clove_define_native(e, "unchecked-multiply", prim_unchecked_mul);
    clove_define_native(e, "numerator",   prim_numerator);
    clove_define_native(e, "denominator", prim_denominator);
    clove_define_native(e, "/",       prim_div);
    clove_define_native(e, "=",       prim_eq);
    clove_define_native(e, "<",       prim_lt);
    clove_define_native(e, ">",       prim_gt);
    clove_define_native(e, "<=",      prim_le);
    clove_define_native(e, ">=",      prim_ge);
    clove_define_native(e, "==",      prim_num_eq);
    clove_define_native(e, "println", prim_println);
    clove_define_native(e, "str",     prim_str);
    clove_define_native(e, "pr-str",  prim_pr_str);
    clove_define_native(e, "print-str",   prim_print_str);
    clove_define_native(e, "println-str", prim_println_str);
    clove_define_native(e, "list",    prim_list);
    clove_define_native(e, "first",   prim_first);
    clove_define_native(e, "second",  prim_second);
    clove_define_native(e, "rest",    prim_rest);
    clove_define_native(e, "next",    prim_next);
    clove_define_native(e, "update",    prim_update);
    clove_define_native(e, "update-in", prim_update_in);
    clove_define_native(e, "assoc-in",  prim_assoc_in);
    clove_define_native(e, "cons",    prim_cons);
    clove_define_native(e, "conj",    prim_conj);
    clove_define_native(e, "count",   prim_count);
    clove_define_native(e, "clove/fn-source*", prim_fn_source);
    clove_define_native(e, "clove/last-trace*", prim_last_trace);
    clove_define_native(e, "clove/pprint-str*", prim_pprint_str);
    clove_define_native(e, "clove/nan?*", prim_nan_p);
    clove_define_native(e, "int-array",  prim_int_array);
    clove_define_native(e, "double-array", prim_double_array);
    clove_define_native(e, "long-array", prim_int_array);
    clove_define_native(e, "byte-array", prim_byte_array);
    clove_define_native(e, "bytes?",     prim_bytes_p);
    clove_define_native(e, "aget",    prim_aget);
    clove_define_native(e, "aset",    prim_aset);
    clove_define_native(e, "alength", prim_alength);
    clove_define_native(e, "nth",     prim_nth);
    clove_define_native(e, "vector",  prim_vector);
    clove_define_native(e, "apply",   prim_apply);
    clove_define_native(e, "not",     prim_not);
    clove_define_native(e, "inc",     prim_inc);
    clove_define_native(e, "dec",     prim_dec);
    clove_define_native(e, "mod",     prim_mod);
    clove_define_native(e, "rem",     prim_rem);
    clove_define_native(e, "map",     prim_map);
    clove_define_native(e, "filter",  prim_filter);
    clove_define_native(e, "reduce",  prim_reduce);
    clove_define_native(e, "range",   prim_range);  /* eager; used during prelude
                                                    * load before the lazy prelude
                                                    * `range` defn shadows it */
    clove_define_native(e, "clove/range-eager",  prim_range);       /* small ranges */
    clove_define_native(e, "clove/range-chunk*", prim_range_chunk); /* lazy chunks */
    clove_define_native(e, "clove/repeat-chunk*", prim_repeat_chunk);
    clove_define_native(e, "clove/repeatedly-chunk*", prim_repeatedly_chunk);
    clove_define_native(e, "take",    prim_take);
    clove_define_native(e, "drop",    prim_drop);
    clove_define_native(e, "reverse", prim_reverse);
    clove_define_native(e, "last",    prim_last);
    clove_define_native(e, "seq",     prim_seq);
    clove_define_native(e, "seq?",    prim_seq_p);
    clove_define_native(e, "type",    prim_type);
    clove_define_native(e, "coro/new",    prim_coro_new);
    clove_define_native(e, "coro/resume", prim_coro_resume);
    clove_define_native(e, "coro/yield",  prim_coro_yield);
    clove_define_native(e, "coro/status", prim_coro_status);
    clove_define_native(e, "coro/alive?", prim_coro_alive);
    clove_define_native(e, "hash",      prim_hash);
    clove_define_native(e, "clove/env*",      prim_getenv_raw);
    clove_define_native(e, "clove/os*",       prim_os);
    clove_define_native(e, "clove/sharedir*", prim_sharedir);
    clove_define_native(e, "clove/exe-sharedir*", prim_exe_sharedir);
    clove_define_native(e, "clove/exe-dir*", prim_exe_dir);
    clove_define_native(e, "int",       prim_int);
    clove_define_native(e, "identical?", prim_identical);
    clove_define_native(e, "with-meta",  prim_with_meta);
    clove_define_native(e, "meta",       prim_meta);
    clove_define_native(e, "clove/var-meta!", prim_var_meta_set);
    clove_define_native(e, "clove/note-method!", prim_note_method);
    clove_define_native(e, "clove/alias*", prim_alias);
    clove_define_native(e, "clove/refer*", prim_refer);
    clove_define_native(e, "clove/current-ns*", prim_current_ns);
    clove_define_native(e, "clove/in-ns*", prim_in_ns);
    clove_define_native(e, "clove/ns-publics*", prim_ns_publics);
    clove_define_native(e, "clove/ns-interns*", prim_ns_interns);
    clove_define_native(e, "clove/namespaces*", prim_namespaces);
    clove_define_native(e, "clove/create-ns*", prim_create_ns);
    clove_define_native(e, "clove/ns-aliases*", prim_ns_aliases);
    clove_define_native(e, "clove/resolve-maybe", prim_resolve_maybe);
    clove_define_native(e, "clove/resolve-var", prim_resolve_var);
    clove_define_native(e, "clove/doc-put*",   prim_doc_put);
    clove_define_native(e, "clove/doc-info*",  prim_doc_info);
    clove_define_native(e, "clove/root-names*", prim_root_names);
    clove_define_native(e, "clove/set-var!", prim_set_var);
    clove_define_native(e, "with-bindings*", prim_with_bindings);
    clove_define_native(e, "get-thread-bindings", prim_get_thread_bindings);
    clove_define_native(e, "push-thread-bindings", prim_push_thread_bindings);
    clove_define_native(e, "pop-thread-bindings", prim_pop_thread_bindings);
    env_define_root(e, intern("clove/dyn-boxes*", 16), NIL);
    dyn_boxes_b = root_binding(e, intern("clove/dyn-boxes*", 16));
    clove_define_native(e, "clove/fn-arities", prim_fn_arities);
    clove_define_native(e, "macroexpand-1", prim_macroexpand_1);
    clove_define_native(e, "clove/eval-forms*", prim_eval_forms);
    clove_define_native(e, "clove/chunk-map*",    prim_chunk_map);
    clove_define_native(e, "clove/chunk-filter*", prim_chunk_filter);
    clove_define_native(e, "clove/onto",          prim_onto);
    clove_define_native(e, "hash-map",  prim_hash_map);
    clove_define_native(e, "get",       prim_get);
    clove_define_native(e, "get-in",    prim_get_in);
    clove_define_native(e, "assoc",     prim_assoc);
    clove_define_native(e, "dissoc",    prim_dissoc);
    clove_define_native(e, "keys",      prim_keys);
    clove_define_native(e, "vals",      prim_vals);
    clove_define_native(e, "contains?", prim_contains_p);
    clove_define_native(e, "merge",     prim_merge);
    clove_define_native(e, "map?",      prim_map_p);
    clove_define_native(e, "set",       prim_set);
    clove_define_native(e, "hash-set",  prim_hash_set);
    clove_define_native(e, "disj",      prim_disj);
    clove_define_native(e, "set?",      prim_set_p);
    clove_define_native(e, "sorted?",   prim_sorted_p);
    clove_define_native(e, "re-find",    prim_re_find);
    clove_define_native(e, "clove/re-find-at", prim_re_find_at);
    clove_define_native(e, "clove/re-match-front", prim_re_match_front);
    clove_define_native(e, "re-matches", prim_re_matches);
    clove_define_native(e, "re-seq",     prim_re_seq);
    clove_define_native(e, "re-replace",  prim_re_replace);
    clove_define_native(e, "re-split",    prim_re_split);
    clove_define_native(e, "format",      prim_format);
    clove_define_native(e, "str/replace", prim_str_replace);
    clove_define_native(e, "Math/sqrt",  prim_sqrt);
    clove_define_native(e, "Math/cbrt",  prim_cbrt);
    clove_define_native(e, "Math/pow",   prim_pow);
    clove_define_native(e, "Math/floor", prim_floor);
    clove_define_native(e, "Math/ceil",  prim_ceil);
    clove_define_native(e, "Math/round", prim_round);
    clove_define_native(e, "Math/abs",   prim_math_abs);
    clove_define_native(e, "Math/trunc", prim_trunc);
    clove_define_native(e, "Math/signum", prim_signum);
    clove_define_native(e, "Math/sin",   prim_sin);
    clove_define_native(e, "Math/cos",   prim_cos);
    clove_define_native(e, "Math/tan",   prim_tan);
    clove_define_native(e, "Math/asin",  prim_asin);
    clove_define_native(e, "Math/acos",  prim_acos);
    clove_define_native(e, "Math/atan",  prim_atan);
    clove_define_native(e, "Math/atan2", prim_atan2);
    clove_define_native(e, "Math/hypot", prim_hypot);
    clove_define_native(e, "Math/sinh",  prim_sinh);
    clove_define_native(e, "Math/cosh",  prim_cosh);
    clove_define_native(e, "Math/tanh",  prim_tanh);
    clove_define_native(e, "Math/asinh", prim_asinh);
    clove_define_native(e, "Math/acosh", prim_acosh);
    clove_define_native(e, "Math/atanh", prim_atanh);
    clove_define_native(e, "Math/exp",   prim_exp);
    clove_define_native(e, "Math/expm1", prim_expm1);
    clove_define_native(e, "Math/log",   prim_log);
    clove_define_native(e, "Math/log10", prim_log10);
    clove_define_native(e, "Math/log2",  prim_log2);
    clove_define_native(e, "Math/log1p", prim_log1p);
    clove_define_native(e, "Math/erf",      prim_erf);
    clove_define_native(e, "Math/erfc",     prim_erfc);
    clove_define_native(e, "Math/gamma",    prim_gamma);
    clove_define_native(e, "Math/loggamma", prim_loggamma);
    /* constants: bound as plain double globals, like Clojure's Math/PI field */
    env_define_root(env_root(e), intern("Math/PI", 7), mk_double(3.14159265358979323846));
    env_define_root(env_root(e), intern("Math/E",  6), mk_double(2.71828182845904523536));
    clove_define_native(e, "rand",       prim_rand);
    clove_define_native(e, "rand-int",   prim_rand_int);
    clove_define_native(e, "read-string", prim_read_string);
    clove_define_native(e, "parse-long",   prim_parse_long);
    clove_define_native(e, "parse-double", prim_parse_double);
    clove_define_native(e, "eval",        prim_eval);
    clove_define_native(e, "peek",        prim_peek);
    clove_define_native(e, "pop",         prim_pop);
    clove_define_native(e, "empty",       prim_empty);
    clove_define_native(e, "nil?",    prim_nil_p);
    clove_define_native(e, "list?",   prim_list_p);
    clove_define_native(e, "vector?", prim_vector_p);
    clove_define_native(e, "number?", prim_number_p);
    clove_define_native(e, "decimal?", prim_decimal_p);
    clove_define_native(e, "clove/->bd", prim_to_bigdec);
    clove_define_native(e, "clove/bd-u", prim_bd_unscaled);
    clove_define_native(e, "clove/bd-s", prim_bd_scale);
    clove_define_native(e, "clove/mk-bd", prim_mk_bigdec);
    clove_define_native(e, "clove/bd->ratio", prim_bd_to_ratio);
    clove_define_native(e, "int?",    prim_int_p);
    clove_define_native(e, "double?", prim_double_p);
    clove_define_native(e, "string?", prim_string_p);
    clove_define_native(e, "char?",   prim_char_p);
    clove_define_native(e, "keyword?", prim_keyword_p);
    clove_define_native(e, "symbol?", prim_symbol_p);
    clove_define_native(e, "fn?",     prim_fn_p);
    clove_define_native(e, "zero?",   prim_zero_p);
    clove_define_native(e, "pos?",    prim_pos_p);
    clove_define_native(e, "neg?",    prim_neg_p);
    clove_define_native(e, "empty?",  prim_empty_p);
    clove_define_native(e, "concat",  prim_concat);
    clove_define_native(e, "gensym",  prim_gensym);
    clove_define_native(e, "gc",      prim_gc);
    clove_define_native(e, "clove/heap-bytes*", prim_heap_bytes);
    clove_define_native(e, "throw",      prim_throw);
    clove_define_native(e, "ex-info",    prim_ex_info);
    clove_define_native(e, "clove/ex-isa?*",   prim_ex_isa);
    clove_define_native(e, "clove/ex-class*",  prim_ex_class);
    clove_define_native(e, "clove/ex-typed*",  prim_ex_typed);
    clove_define_native(e, "ex-message", prim_ex_message);
    clove_define_native(e, "ex-data",    prim_ex_data);
    clove_define_native(e, "atom",    prim_atom);
    clove_define_native(e, "clove/atom-watches",  prim_atom_watches);
    clove_define_native(e, "clove/atom-watches!", prim_atom_set_watches);
    clove_define_native(e, "deref",   prim_deref);
    clove_define_native(e, "reset!",  prim_reset);
    clove_define_native(e, "swap!",   prim_swap);
    clove_define_native(e, "compare", prim_compare);
    clove_define_native(e, "sort",    prim_sort);
    clove_define_native(e, "sorted-set",    prim_sorted_set);
    clove_define_native(e, "sorted-set-by", prim_sorted_set_by);
    clove_define_native(e, "sorted-map",    prim_sorted_map);
    clove_define_native(e, "sorted-map-by", prim_sorted_map_by);
    clove_define_native(e, "subseq",        prim_subseq);
    clove_define_native(e, "rsubseq",       prim_rsubseq);
    clove_define_native(e, "rseq",          prim_rseq);
    clove_define_native(e, "subvec",        prim_subvec);
    clove_define_native(e, "clove/vec-push-front*", prim_vec_push_front);
    clove_define_native(e, "vec",     prim_vec);
    clove_define_native(e, "transient",   prim_transient);
    clove_define_native(e, "clove/editable?", prim_editable_p);
    clove_define_native(e, "persistent!", prim_persistent_bang);
    clove_define_native(e, "frequencies", prim_frequencies);
    clove_define_native(e, "group-by", prim_group_by);
    clove_define_native(e, "conj!",       prim_conj_bang);
    clove_define_native(e, "assoc!",      prim_assoc_bang);
    clove_define_native(e, "pop!",        prim_pop_bang);
    clove_define_native(e, "dissoc!",     prim_dissoc_bang);
    clove_define_native(e, "disj!",       prim_disj_bang);
    clove_define_native(e, "name",    prim_name);
    clove_define_native(e, "keyword", prim_keyword);
    clove_define_native(e, "symbol",  prim_symbol);
    clove_define_native(e, "quot",    prim_quot);
    clove_define_native(e, "subs",    prim_subs);
    clove_define_native(e, "slurp",   prim_slurp);
    clove_define_native(e, "spit",    prim_spit);
    clove_define_native(e, "set-validator!", prim_set_validator);
    clove_define_native(e, "clove/file-op*", prim_file_op);
    clove_define_native(e, "get-validator",  prim_get_validator);
    clove_define_native(e, "clove/mtime*", prim_mtime);
    clove_define_native(e, "clove/now-ms*", prim_now_ms);
    clove_define_native(e, "clove/now-us*", prim_now_us);
    clove_define_native(e, "clove/getpid", prim_getpid);
    clove_define_native(e, "clove/getuid", prim_getuid);
    clove_define_native(e, "clove/exit*", prim_exit);
    clove_define_native(e, "clove/sleep-ms*", prim_sleep_ms);
    clove_define_native(e, "clove/poll-fds*", prim_poll_fds);
    clove_define_native(e, "clove/epoch*", prim_epoch);
    clove_define_native(e, "read-line", prim_read_line);
    clove_define_native(e, "clove/stdin-slurp*", prim_stdin_slurp);
    clove_define_native(e, "flush", prim_flush);
    clove_define_native(e, "clove/isatty*", prim_isatty);
    clove_define_native(e, "clove/raw-mode*", prim_raw_mode);
#ifndef CLOVE_NO_MAIN
    clove_define_native(e, "clove/repl-edit*", prim_repl_edit);
    clove_define_native(e, "clove/repl-log*", prim_repl_log);
    clove_define_native(e, "clove/edit-mode", prim_edit_mode);
#endif
    clove_define_native(e, "clove/read-key*", prim_read_key);
    clove_define_native(e, "clove/term-size*", prim_term_size);
    clove_define_native(e, "clove/dir?*",  prim_dir_p);
    clove_define_native(e, "clove/list-dir*", prim_list_dir);
    clove_define_native(e, "pr",      prim_pr);
    clove_define_native(e, "prn",     prim_prn);
    clove_define_native(e, "print",   prim_print);
    clove_define_native(e, "str/upper-case",   prim_upper_case);
    clove_define_native(e, "str/lower-case",   prim_lower_case);
    clove_define_native(e, "str/trim",         prim_trim);
    clove_define_native(e, "str/split",        prim_split);
    clove_define_native(e, "str/starts-with?", prim_starts_with);
    clove_define_native(e, "clove/str-starts-at?", prim_starts_at);
    clove_define_native(e, "str/ends-with?",   prim_ends_with);
    clove_define_native(e, "str/includes?",    prim_includes);
    clove_define_native(e, "clove/str-nbytes*", prim_str_nbytes);
    clove_define_native(e, "clove/str-bytes*",  prim_str_bytes);
    clove_define_native(e, "clove/bytes->str*", prim_bytes_to_str);
    clove_define_native(e, "clove/read-one*",   prim_read_one);
    clove_define_native(e, "clove/tz-offset-ms*", prim_tz_offset);
    clove_define_native(e, "clove/system-tz*", prim_system_tz);
    clove_define_native(e, "str/index-of",     prim_index_of);
    clove_define_native(e, "str/replace-first", prim_replace_first);
    clove_define_native(e, "bit-and", prim_bit_and);
    clove_define_native(e, "bit-or",  prim_bit_or);
    clove_define_native(e, "bit-xor", prim_bit_xor);
    clove_define_native(e, "bit-not", prim_bit_not);
    clove_define_native(e, "bit-and-not", prim_bit_and_not);
    clove_define_native(e, "bit-shift-left",  prim_bsl);
    clove_define_native(e, "bit-shift-right", prim_bsr);
    clove_define_native(e, "unsigned-bit-shift-right", prim_ubsr);
    clove_define_native(e, "bit-test",  prim_bit_test);
    clove_define_native(e, "bit-set",   prim_bit_set);
    clove_define_native(e, "bit-clear", prim_bit_clear);
    clove_define_native(e, "bit-flip",  prim_bit_flip);
    clove_define_native(e, "char", prim_char);
    clove_define_native(e, "str/blank?",       prim_blank_p);
    clove_eval_string(e, PRELUDE);
    /* Lazy core: shadows the eager natives so pipelines compose lazily.
     * Eager consumers (reduce, count, into, vec, sort...) realize via
     * to_seq, so finite pipelines behave identically. */
    clove_eval_string(e,
        "(def range* range)\n"
        "(defn range\n"
        "  ([] (iterate inc 0))\n"
        "  ([n] (range* n)) ([a b] (range* a b)) ([a b s] (range* a b s)))\n"
        /* (f x) must stay deferred: forcing cell N must not compute cell
         * N+1's value (take-while boundaries, effectful fns) */
        "(defn iterate [f x] (cons x (lazy-seq (iterate f (f x)))))\n"
        "(defn map\n"
        "  ([f c] (lazy-seq (when-let [s (seq c)]\n"
        "                     (cons (f (first s)) (map f (rest s))))))\n"
        "  ([f c1 c2] (lazy-seq (let [s1 (seq c1) s2 (seq c2)]\n"
        "                         (when (and s1 s2)\n"
        "                           (cons (f (first s1) (first s2))\n"
        "                                 (map f (rest s1) (rest s2))))))))\n"
        "(defn filter [pred c]\n"
        "  (lazy-seq (when-let [s (seq c)]\n"
        "              (if (pred (first s))\n"
        "                (cons (first s) (filter pred (rest s)))\n"
        "                (filter pred (rest s))))))\n"
        "(defn take [n c]\n"
        "  (lazy-seq (when (> n 0)\n"
        "              (when-let [s (seq c)]\n"
        "                (cons (first s) (take (dec n) (rest s)))))))\n"
        "(defn take-while [pred c]\n"
        "  (lazy-seq (when-let [s (seq c)]\n"
        "              (when (pred (first s))\n"
        "                (cons (first s) (take-while pred (rest s)))))))\n"
        /* lazy + chunked (256/chunk), spliced in place via clove/onto, so
           (vec (repeat n x)) builds a vector without per-element lazy overhead */
        "(defn clove/repeat* [x n]\n"
        "  (lazy-seq\n"
        "    (when (or (nil? n) (pos? n))\n"
        "      (let [k (if n (min n 256) 256)]\n"
        "        (clove/onto (clove/repeat-chunk* x k) (clove/repeat* x (when n (- n k))))))))\n"
        "(defn repeat\n"
        "  ([x] (clove/repeat* x nil))\n"
        "  ([n x] (if (pos? n) (clove/repeat* x n) ())))\n"
        "(defn concat\n"
        "  ([] (list))\n"
        "  ([a] (lazy-seq (seq a)))\n"
        "  ([a b] (lazy-seq (if-let [s (seq a)]\n"
        "                     (cons (first s) (concat (rest s) b))\n"
        "                     (seq b))))\n"
        "  ([a b & more]\n"
        "   (let [cat (fn cat [xys zs]\n"   /* lazy: consume one seq, then move to the next */
        "               (lazy-seq\n"
        "                 (if-let [s (seq xys)]\n"
        "                   (cons (first s) (cat (rest s) zs))\n"
        "                   (when (seq zs) (cat (first zs) (rest zs))))))]\n"
        "     (cat (concat a b) more))))\n"
        "(defn cycle [c] (lazy-seq (when (seq c) (concat c (cycle c)))))\n"
        "(defn map-xf [f]\n"
        "  (fn [rf] (fn ([] (rf)) ([acc] (rf acc)) ([acc x] (rf acc (f x)))\n"
        "             ([acc x & xs] (rf acc (apply f x xs))))))\n"   /* multi-coll transduce */
        "(defn filter-xf [pred]\n"
        "  (fn [rf] (fn ([] (rf)) ([acc] (rf acc))\n"
        "             ([acc x] (if (pred x) (rf acc x) acc)))))\n"
        "(defn take-xf [n]\n"
        "  (fn [rf]\n"
        "    (let [left (volatile! n)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x]\n"
        "         (let [k @left]\n"
        "           (vreset! left (dec k))\n"
        "           (cond (pos? (dec k)) (rf acc x)\n"
        "                 (pos? k) (ensure-reduced (rf acc x))\n"
        "                 :else (ensure-reduced acc))))))))\n"
        "(defn drop-xf [n]\n"
        "  (fn [rf]\n"
        "    (let [left (volatile! n)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (if (pos? @left) (do (vswap! left dec) acc) (rf acc x)))))))\n"
        "(defn keep-xf [f]\n"
        "  (fn [rf] (fn ([] (rf)) ([acc] (rf acc))\n"
        "             ([acc x] (let [v (f x)] (if (nil? v) acc (rf acc v)))))))\n"
        "(defn mapcat-xf [f]\n"
        "  (fn [rf]\n"
        "    (fn ([] (rf)) ([acc] (rf acc))\n"
        "      ([acc x]\n"
        "       (loop [acc acc s (seq (f x))]\n"
        "         (if s\n"
        "           (let [r (rf acc (first s))]\n"
        "             (if (reduced? r) r (recur r (next s))))\n"
        "           acc))))))\n"
        "(defn distinct-xf []\n"
        "  (fn [rf]\n"
        "    (let [seen (volatile! #{})]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (if (contains? @seen x) acc\n"
        "                     (do (vswap! seen conj x) (rf acc x))))))))\n"
        "(defn transduce\n"
        "  ([xform f coll] (transduce xform f (f) coll))\n"
        "  ([xform f init coll]\n"
        "   (let [rf (xform f)] (rf (reduce rf init coll)))))\n"
        "(defn sequence*2 [xform coll]\n"
        "  (let [buf (volatile! []) done (volatile! false)\n"
        "        rf (xform (fn ([] nil) ([acc] acc) ([acc x] (vswap! buf conj x) acc)))\n"
        "        step (fn step [s]\n"
        "               (lazy-seq\n"
        "                 (loop [s s]\n"
        "                   (let [b @buf]\n"
        "                     (cond\n"
        "                       (seq b) (do (vreset! buf []) (concat b (step s)))\n"
        "                       @done nil\n"
        "                       :else (let [xs (seq s)]\n"
        "                               (if (and xs (not (reduced? (rf nil (first xs)))))\n"
        "                                 (recur (rest xs))\n"
        "                                 (do (vreset! done true) (rf nil) (recur nil)))))))))]\n"
        "    (step coll)))\n"
        "(defn eduction [& args]\n"
        "  (sequence*2 (apply comp (butlast args)) (last args)))\n"
        /* cheap tier */
        "(defn dedupe [coll]\n"
        "  (lazy-seq (when-let [s (seq coll)]\n"
        "              (cons (first s)\n"
        "                    (dedupe (drop-while (fn [x] (= x (first s))) (rest s)))))))\n"
        "(defn partition-by [f coll]\n"
        "  (lazy-seq (when-let [s (seq coll)]\n"
        "              (let [v (f (first s))\n"
        "                    run (take-while (fn [x] (= v (f x))) s)]\n"
        "                (cons run (partition-by f (drop (count run) s)))))))\n"
        "(defn split-with [pred coll]\n"
        "  [(take-while pred coll) (drop-while pred coll)])\n"
        "(defn tree-seq [branch? children root]\n"
        "  (lazy-seq (cons root (when (branch? root)\n"
        "                         (mapcat (fn [c] (tree-seq branch? children c))\n"
        "                                 (children root))))))\n"
        "(defmacro lazy-cat [& colls] `(concat ~@(map (fn [c] `(lazy-seq ~c)) colls)))\n"
        "(defn run! [f coll] (doseq [x coll] (f x)) nil)\n"
        "(defn not-any? [pred coll] (not (some pred coll)))\n"
        "(defn not-every? [pred coll] (not (every? pred coll)))\n"
        "(defn edn/read-string [s] (read-string s))\n"
        "(defn pprint ([x] (pprint x 80)) ([x w] (println (clove/pprint-str* x (if (int? w) w 80)))))\n"
        "(def *e nil)\n"
        "(defn pst\n"
        "  \"Prints the message and trace of the most recent error (or of e).\"\n"
        "  ([] (pst *e))\n"
        "  ([e]\n"
        "   (when e\n"
        "     (println (or (and (map? e) (ex-message e))\n"
        "                  (if (string? e) e (pr-str e)))))\n"
        "   (when-let [t (clove/last-trace*)] (print t))\n"
        "   nil))\n"
        "(defn clove/dir* [n]\n"
        "  (when-not (find-ns n) (try (require n) (catch Exception e nil)))\n"
        "  (run! println (sort (map str (keys (ns-publics n)))))\n"
        "  nil)\n"
        "(defmacro dir\n"
        "  \"Prints the sorted public names of a namespace: (dir clojure.string).\"\n"
        "  [n] (list 'clove/dir* (list 'quote n)))\n"
        "(defmacro dbg\n"
        "  \"Prints file:line, the expression, and its value; returns the value.\n"
        "  Wrap any subexpression: (+ 1 (dbg (* 2 3))). Reader shorthand: #p expr.\"\n"
        "  [expr]\n"
        "  (let [m (meta &form)\n"
        "        loc (if (and m (get m :file)) (str (get m :file) \":\" (get m :line) \" \") \"\")\n"
        "        v (gensym \"dbgv\")]\n"
        "    (list 'let [v expr]\n"
        "          (list 'println (str \"#dbg \" loc (pr-str expr) \" =>\") (list 'pr-str v))\n"
        "          v)))\n"
            "(defn clove/vendor-walk* [d]\n"
            "  (mapcat (fn [n] (let [p (str d \"/\" n)]\n"
            "                    (if (fs/directory? p) (clove/vendor-walk* p) [p])))\n"
            "          (fs/list-dir d)))\n"
            "(defn clove/vendor-unjar* [jar dir]\n"
            "  (fs/create-dir dir)\n"
            "  (or (zero? (:exit (process/sh \"unzip\" \"-q\" \"-o\" jar \"-d\" dir)))\n"
            "      (zero? (:exit (process/sh \"bsdtar\" \"-xf\" jar \"-C\" dir)))\n"
            "      (throw (ex-info \"cannot extract jar: need unzip or bsdtar on PATH\" {}))))\n"
            "(def clove/vendor-repos*\n"
            "  ;; [url display-name] pairs tried in order; an atom so tests (or users\n"
            "  ;; with a mirror) can point maven resolution elsewhere, incl. file:// dirs\n"
            "  (atom [[\"https://repo.clojars.org/\" \"Clojars\"]\n"
            "         [\"https://repo1.maven.org/maven2/\" \"Maven Central\"]]))\n"
            "(defn clove/vendor-maven* [repo repo-name coord tmp ver]\n"
            "  ;; nil when the coord (at ver, if pinned) isn't in this maven repo;\n"
            "  ;; else the extracted root\n"
            "  (let [[g a] (str/split coord \"/\")\n"
            "        base (str repo (str/replace g \".\" \"/\") \"/\" a)\n"
            "        ver (or ver\n"
            "                (let [meta (:out (process/sh \"curl\" \"-fsSL\" (str base \"/maven-metadata.xml\")))]\n"
            "                  (and meta (or (second (re-find #\"<release>([^<]+)</release>\" meta))\n"
            "                                (last (map second (re-seq #\"<version>([^<]+)</version>\" meta)))))))]\n"
            "    (when ver\n"
            "      (let [jar (str tmp \".jar\")\n"
            "            url (str base \"/\" ver \"/\" a \"-\" ver \".jar\")]\n"
            "        (println (str \"Fetching \" repo-name \" \" coord \" \" ver \" ...\"))\n"
            "        (if (zero? (:exit (process/sh \"curl\" \"-fsSL\" url \"-o\" jar)))\n"
            "          (do (clove/vendor-unjar* jar tmp)\n"
            "              (process/sh \"rm\" \"-f\" jar)\n"
            "              tmp)\n"
            "          (do (process/sh \"rm\" \"-f\" jar) nil))))))\n"
            "(defn clove/vendor-clojars* [coord tmp & [ver]]\n"
            "  (some (fn [[repo nm]] (clove/vendor-maven* repo nm coord tmp ver))\n"
            "        (deref clove/vendor-repos*)))\n"
            "(defn clove/vendor-git* [url tmp]\n"
            "  (println (str \"Cloning \" url \" ...\"))\n"
            "  (let [r (process/sh \"git\" \"clone\" \"--depth\" \"1\" \"--quiet\" url tmp)]\n"
            "    (when-not (zero? (:exit r))\n"
            "      (println (:err r))\n"
            "      (throw (ex-info (str \"git clone failed for \" url) {}))))\n"
            "  (cond (fs/directory? (str tmp \"/src/main/clojure\")) (str tmp \"/src/main/clojure\")\n"
            "        (fs/directory? (str tmp \"/src\"))              (str tmp \"/src\")\n"
            "        :else tmp))\n"
            "(defn clove/vendor-copy* [root]\n"
            "  ;; copy root's .clj/.cljc sources into ./vendor/, returning the rel paths\n"
            "  (let [rels (->> (clove/vendor-walk* root)\n"
            "                  (map (fn [p] (subs p (inc (count root)))))\n"
            "                  (filter (fn [rel]\n"
            "                    (and (re-find #\"\\.cljc?$\" rel)\n"
            "                         ;; only TOP-LEVEL test/dev dirs: a mid-path segment like\n"
            "                         ;; clojure/test/check.cljc is a package name, not a test dir\n"
            "                         (not (re-find #\"^(META-INF|test|tests|dev|examples?|perf|bench)/\" rel))\n"
            "                         (not (re-find #\"^(project\\.clj|build\\.clj|profiles\\.clj|deps\\.cljs|data_readers\\.cljc?)$\" rel))))))]\n"
            "    (doseq [rel rels]\n"
            "      (let [dst (str \"vendor/\" rel)]\n"
            "        (when-let [dir (fs/parent dst)] (fs/create-dir dir))\n"
            "        (spit dst (slurp (str root \"/\" rel)))))\n"
            "    (vec rels)))\n"
            "(defn clove/vendor-report* [rels]\n"
            "  (let [nss (map (fn [rel] (-> rel (str/replace #\"\\.cljc?$\" \"\")\n"
            "                                   (str/replace \"/\" \".\")\n"
            "                                   (str/replace \"_\" \"-\")))\n"
            "                 (sort (distinct rels)))\n"
            "        try-ns (fn [n] (try (require (symbol n)) :ok\n"
            "                            (catch Exception e (or (ex-message e) \"load failed\"))))\n"
            "        pass1 (map (fn [n] [n (try-ns n)]) nss)\n"
            "        ;; second chance: alphabetical order can try a ns before the\n"
            "        ;; sibling it requires; a retry after everything else loaded\n"
            "        ;; clears those ordering artifacts\n"
            "        final (map (fn [[n r]] [n (if (= r :ok) :ok (try-ns n))]) pass1)]\n"
            "    (doseq [[n r] final]\n"
            "      (if (= r :ok)\n"
            "        (println (str \"  (require '\" n \")   ; loads OK\"))\n"
            "        (println (str \"  (require '\" n \")   ; FAILS: \" r\n"
            "                      \" — JVM-interop-heavy libraries may need porting\"))))))\n"
            "(defn clove/vendor!\n"
            "  \"Fetch a pure-Clojure library into ./vendor/ and report which of its\n"
            "  namespaces load. Accepts Clojars group/artifact or GitHub user/repo\n"
            "  coordinates, a git URL, or a .jar URL.\"\n"
            "  [src]\n"
            "  (require 'fs) (require 'process)\n"
            "  (let [src (str src)\n"
            "      coord? (re-matches #\"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+\" src)\n"
            "      nm  (str/replace (last (str/split src \"/\")) #\"\\.(git|jar)$\" \"\")\n"
            "      tmp (str (fs/temp-dir) \"/clove-vendor-\" nm)]\n"
            "  (process/sh \"rm\" \"-rf\" tmp)\n"
            "  (let [root (cond\n"
            "               (re-find #\"\\.jar$\" src)\n"
            "               (do (when-not (zero? (:exit (process/sh \"curl\" \"-fsSL\" src \"-o\" (str tmp \".jar\"))))\n"
            "                     (throw (ex-info (str \"download failed: \" src) {})))\n"
            "                   (clove/vendor-unjar* (str tmp \".jar\") tmp)\n"
            "                   (process/sh \"rm\" \"-f\" (str tmp \".jar\"))\n"
            "                   tmp)\n"
            "               coord?\n"
            "               (or (clove/vendor-clojars* src tmp)\n"
            "                   (clove/vendor-git* (str \"https://github.com/\" src) tmp))\n"
            "               :else (clove/vendor-git* src tmp))\n"
            "        rels (clove/vendor-copy* root)]\n"
            "    (when (empty? rels)\n"
            "      (throw (ex-info (str \"no .clj/.cljc sources found under \" root) {})))\n"
            "    (process/sh \"rm\" \"-rf\" tmp)\n"
            "    (println (str \"Vendored \" (count rels) \" file(s) into vendor/.\"))\n"
            "    (clove/vendor-report* rels)\n"
            "    true)))"
            "(def vendor! clove/vendor!)\n"
            /* deps.edn mode: `clove vendor` with no argument (or a deps.edn path)
             * resolves :deps — :mvn/version from the maven repos (transitively,
             * via the jars' poms), :git/url + :git/sha|:git/tag via clone
             * (io.github and com.github lib names infer the URL), :local/root
             * by copy; git and local deps recurse into their own deps.edn. */
            "(defn clove/pom-parse-deps* [xml]\n"
            "  ;; compile/runtime-scope, non-optional, property-free deps of one pom\n"
            "  (when-let [block (second (re-find #\"(?s)<dependencies>(.*?)</dependencies>\" xml))]\n"
            "    (keep (fn [d]\n"
            "            (let [tag (fn [t] (second (re-find (re-pattern (str \"(?s)<\" t \">([^<]+)</\" t \">\")) d)))\n"
            "                  g (tag \"groupId\") a (tag \"artifactId\") v (tag \"version\")]\n"
            "              (when (and g a v\n"
            "                         (not (re-find #\"\\$\\{\" v))\n"
            "                         (not (contains? #{\"test\" \"provided\"} (tag \"scope\")))\n"
            "                         (not= (tag \"optional\") \"true\")\n"
            "                         (not= (str g \"/\" a) \"org.clojure/clojure\"))\n"
            "                [(symbol (str g \"/\" a)) {:mvn/version v}])))\n"
            "          (map second (re-seq #\"(?s)<dependency>(.*?)</dependency>\" block)))))\n"
            "(defn clove/pom-deps* [root]\n"
            "  (vec (mapcat (fn [p] (clove/pom-parse-deps* (slurp p)))\n"
            "               (filter (fn [p] (re-find #\"pom\\.xml$\" p))\n"
            "                       (clove/vendor-walk* root)))))\n"
            "(defn clove/deps-file-deps* [path]\n"
            "  ;; [[lib coord] ...] from a deps.edn's :deps, nil if absent/unreadable\n"
            "  (when-let [s (clove/slurp-maybe path)]\n"
            "    (try (seq (get (read-string s) :deps))\n"
            "         (catch Exception e\n"
            "           (println (str \"  warning: unreadable \" path \": \" (ex-message e)))\n"
            "           nil))))\n"
            "(defn clove/vendor-git-dep* [lib coord tmp]\n"
            "  ;; clone lib at :git/sha (or :git/tag); => [src-root project-root]\n"
            "  (let [url (or (get coord :git/url)\n"
            "                (let [g (namespace lib) n (name lib)]\n"
            "                  (cond (and g (str/starts-with? g \"io.github.\"))  (str \"https://github.com/\" (subs g 10) \"/\" n)\n"
            "                        (and g (str/starts-with? g \"com.github.\")) (str \"https://github.com/\" (subs g 11) \"/\" n)\n"
            "                        :else nil)))\n"
            "        sha (get coord :git/sha) tag (get coord :git/tag)]\n"
            "    (when-not url (throw (ex-info (str \"vendor: no :git/url for \" lib) {})))\n"
            "    (println (str \"Cloning \" url \" ...\"))\n"
            "    (let [r (if (and tag (not sha))\n"
            "              (process/sh \"git\" \"clone\" \"--depth\" \"1\" \"--branch\" tag \"--quiet\" url tmp)\n"
            "              (process/sh \"git\" \"clone\" \"--quiet\" url tmp))]\n"
            "      (when-not (zero? (:exit r))\n"
            "        (println (:err r))\n"
            "        (throw (ex-info (str \"git clone failed for \" url) {}))))\n"
            "    (when sha\n"
            "      (when-not (zero? (:exit (process/sh \"git\" \"-C\" tmp \"checkout\" \"--quiet\" sha)))\n"
            "        (throw (ex-info (str \"vendor: git checkout \" sha \" failed for \" lib) {}))))\n"
            "    (let [proot (if-let [sub (get coord :deps/root)] (str tmp \"/\" sub) tmp)]\n"
            "      [(cond (fs/directory? (str proot \"/src/main/clojure\")) (str proot \"/src/main/clojure\")\n"
            "             (fs/directory? (str proot \"/src\"))              (str proot \"/src\")\n"
            "             :else proot)\n"
            "       proot])))\n"
            "(defn clove/vendor-dep-1* [lib coord basedir]\n"
            "  ;; vendor one dep; => [rels next-deps next-basedir]\n"
            "  (let [tmp (str (fs/temp-dir) \"/clove-vendor-\" (str/replace (str lib) \"/\" \"_\"))]\n"
            "    (process/sh \"rm\" \"-rf\" tmp)\n"
            "    (cond\n"
            "      (get coord :local/root)\n"
            "      (let [proot (let [r (get coord :local/root)]\n"
            "                    (if (str/starts-with? r \"/\") r (str basedir \"/\" r)))\n"
            "            src (cond (fs/directory? (str proot \"/src/main/clojure\")) (str proot \"/src/main/clojure\")\n"
            "                      (fs/directory? (str proot \"/src\"))              (str proot \"/src\")\n"
            "                      :else proot)]\n"
            "        [(clove/vendor-copy* src) (clove/deps-file-deps* (str proot \"/deps.edn\")) proot])\n"
            "      (get coord :mvn/version)\n"
            "      (let [root (or (clove/vendor-clojars* (str lib) tmp (get coord :mvn/version))\n"
            "                     (throw (ex-info (str \"vendor: cannot fetch \" lib \" \"\n"
            "                                          (get coord :mvn/version)) {})))\n"
            "            rels (clove/vendor-copy* root)\n"
            "            next (clove/pom-deps* root)]\n"
            "        (process/sh \"rm\" \"-rf\" tmp)\n"
            "        [rels next nil])\n"
            "      :else\n"
            "      (let [[src proot] (clove/vendor-git-dep* lib coord tmp)\n"
            "            rels (clove/vendor-copy* src)\n"
            "            next (vec (clove/deps-file-deps* (str proot \"/deps.edn\")))]\n"
            "        (process/sh \"rm\" \"-rf\" tmp)\n"
            "        [rels next nil]))))\n"
            "(defn clove/vendor-deps!\n"
            "  \"Vendor every dependency of a deps.edn (its :deps map, transitively)\n"
            "  into ./vendor/ and report which namespaces load.\"\n"
            "  [deps-path]\n"
            "  (require 'fs) (require 'process)\n"
            "  (let [deps (clove/deps-file-deps* deps-path)]\n"
            "    (when-not deps\n"
            "      (throw (ex-info (str \"vendor: no :deps map found in \" deps-path) {})))\n"
            "    (let [basedir (or (fs/parent deps-path) \".\")\n"
            "          seen (atom {}) rels (atom [])]\n"
            "      (loop [work (mapv (fn [[l c]] [l c basedir]) deps)]\n"
            "        (when-let [[lib coord bdir] (first work)]\n"
            "          (let [more (vec (rest work))]\n"
            "            (if (contains? (deref seen) lib)\n"
            "              (do (when (not= (get (deref seen) lib) coord)\n"
            "                    (println (str \"  note: \" lib \" already vendored as \"\n"
            "                                  (pr-str (get (deref seen) lib)) \"; skipping \" (pr-str coord))))\n"
            "                  (recur more))\n"
            "              (do (swap! seen assoc lib coord)\n"
            "                  (println (str \"Vendoring \" lib \" \" (pr-str coord)))\n"
            "                  (let [[rs next nbase] (clove/vendor-dep-1* lib coord bdir)]\n"
            "                    (when (empty? rs)\n"
            "                      (println (str \"  (no Clojure sources in \" lib \" — a Java library?)\")))\n"
            "                    (swap! rels into rs)\n"
            "                    (recur (into more (mapv (fn [[l c]] [l c nbase]) (vec next))))))))))\n"
            "      (println (str \"Vendored \" (count (distinct (deref rels))) \" file(s) into vendor/ \"\n"
            "                    \"from \" (count (deref seen)) \" dep(s).\"))\n"
            "      (clove/vendor-report* (deref rels))\n"
            "      true)))\n"
            "(defn clove/vendor-main! []\n"
            "  ;; `clove vendor` CLI entry: no arg => ./deps.edn; a deps.edn path => that\n"
            "  ;; file; anything else => the single-library vendor! path\n"
            "  (let [a (first *args*)]\n"
            "    (cond\n"
            "      (nil? a)\n"
            "      (if (clove/slurp-maybe \"deps.edn\")\n"
            "        (clove/vendor-deps! \"deps.edn\")\n"
            "        (throw (ex-info (str \"usage: clove vendor [deps.edn | group/artifact | git-url | jar-url]\"\n"
            "                             \" (no deps.edn in the current directory)\") {})))\n"
            "      (re-find #\"deps\\.edn$\" (str a)) (clove/vendor-deps! (str a))\n"
            "      :else (clove/vendor! a))))\n"
        "(def clove/trace-depth* (atom 0))\n"
        "(def clove/traced* (atom {}))\n"
        "(defn clove/trace-wrap* [nm f]\n"
        "  (fn [& args]\n"
        "    (let [pad (apply str (repeat (deref clove/trace-depth*) \"|  \"))]\n"
        "      (println (str \"TRACE \" pad \"(\" nm\n"
        "                    (apply str (map (fn [a] (str \" \" (pr-str a))) args)) \")\"))\n"
        "      (swap! clove/trace-depth* inc)\n"
        "      (try\n"
        "        (let [r (apply f args)]\n"
        "          (println (str \"TRACE \" pad \"=> \" (pr-str r)))\n"
        "          r)\n"
        "        (finally (swap! clove/trace-depth* dec))))))\n"
        "(defn clove/trace-var* [sym]\n"
        "  (let [v (resolve sym)]\n"
        "    (cond (nil? v) (println (str \"trace-vars: no var named \" sym))\n"
        "          (contains? (deref clove/traced*) sym) nil\n"
        "          :else (let [orig (deref v)]\n"
        "                  (if (fn? orig)\n"
        "                    (do (swap! clove/traced* assoc sym orig)\n"
        "                        (alter-var-root v (fn [_] (clove/trace-wrap* sym orig))))\n"
        "                    (println (str \"trace-vars: \" sym \" is not a fn\"))))))\n"
        "  sym)\n"
        "(defn clove/untrace-var* [sym]\n"
        "  (when-let [orig (get (deref clove/traced*) sym)]\n"
        "    (alter-var-root (resolve sym) (fn [_] orig))\n"
        "    (swap! clove/traced* dissoc sym))\n"
        "  sym)\n"
        "(defmacro trace-vars\n"
        "  \"Wraps the named fns to print depth-indented call/return lines.\n"
        "  Undo with untrace-vars. (trace-vars f g)\"\n"
        "  [& syms]\n"
        "  (cons 'do (map (fn [s] (list 'clove/trace-var* (list 'quote s))) syms)))\n"
        "(defmacro untrace-vars\n"
        "  \"Restores fns wrapped by trace-vars. With no args, untraces everything.\"\n"
        "  [& syms]\n"
        "  (if (seq syms)\n"
        "    (cons 'do (map (fn [s] (list 'clove/untrace-var* (list 'quote s))) syms))\n"
        "    (list 'run! 'clove/untrace-var* (list 'keys (list 'deref 'clove/traced*)))))\n"
        "(defn clove/repeatedly* [f n]\n"   /* lazy + chunked, like repeat */
        "  (lazy-seq\n"
        "    (when (or (nil? n) (pos? n))\n"
        "      (let [k (if n (min n 256) 256)]\n"
        "        (clove/onto (clove/repeatedly-chunk* f k) (clove/repeatedly* f (when n (- n k))))))))\n"
        "(defn repeatedly\n"
        "  ([f] (clove/repeatedly* f nil))\n"
        "  ([n f] (if (pos? n) (clove/repeatedly* f n) ())))\n"
        "(defn drop [n c]\n"
        "  (lazy-seq (loop [n n s (seq c)]\n"
        "              (if (and (pos? n) s) (recur (dec n) (seq (rest s))) s))))\n"
        "(defn mapcat [f c]\n"
        "  (lazy-seq (when-let [s (seq c)]\n"
        "              (concat (f (first s)) (mapcat f (rest s))))))\n"
        "(defn clove/chunked [step f c]\n"
        "  (lazy-seq (when-let [s (seq c)]\n"
        "              (let [pair (step f s 32)]\n"
        "                (clove/onto (nth pair 0)\n"
        "                           (clove/chunked step f (nth pair 1)))))))\n"
        "(def clove/map2 map)\n"
        "(defn map\n"
        "  ([f c] (clove/chunked clove/chunk-map* f c))\n"
        "  ([f c1 c2] (clove/map2 f c1 c2)))\n"
        "(defn filter [pred c] (clove/chunked clove/chunk-filter* pred c))\n"
        /* range: lazy + chunked (4096/chunk) so streaming consumers keep only a
           chunk live instead of the whole range; small bounded INTEGER ranges
           stay eager (no lazy-seq overhead in hot loops). (range) is infinite. */
        "(defn clove/range* [start end step]\n"
        "  (lazy-seq\n"
        "    (let [pair (clove/range-chunk* start end step 4096)\n"
        "          chunk (nth pair 0)]\n"
        "      (when (seq chunk)\n"
        "        (clove/onto chunk (clove/range* (nth pair 1) end step))))))\n"
        "(defn clove/range-small? [start end step]\n"
        "  (and (integer? start) (integer? end) (integer? step) (not (zero? step))\n"
        "       (let [n (quot (- end start) step)] (and (> n 0) (<= n 4096)))))\n"
        "(defn range\n"
        "  ([] (clove/range* 0 nil 1))\n"
        "  ([end] (range 0 end 1))\n"
        "  ([start end] (range start end 1))\n"
        "  ([start end step]\n"
        "   (cond\n"
        "     (zero? step) (if (= start end) () (repeat start))\n"
        "     (clove/range-small? start end step)\n"
        "     (clove/range-eager start end step)\n"
        "     :else (clove/range* start end step))))\n"
        "(defn interleave\n"
        "  ([] (list)) ([c1] (lazy-seq c1))\n"
        "  ([c1 c2]\n"
        "   (lazy-seq (let [s1 (seq c1) s2 (seq c2)]\n"
        "               (when (and s1 s2)\n"
        "                 (cons (first s1)\n"
        "                       (cons (first s2)\n"
        "                             (interleave (rest s1) (rest s2))))))))\n"
        "  ([c1 c2 & colls]\n"
        "   (lazy-seq (let [ss (map seq (cons c1 (cons c2 colls)))]\n"
        "               (when (every? identity ss)\n"
        "                 (concat (map first ss)\n"
        "                         (apply interleave (map rest ss))))))))\n"
        /* ── transducer arities ──
         * The xf builders above become the 1-arity of the seq functions,
         * Clojure-style: (map f) is a transducer. Current impls are
         * captured under clove/ names first, then each fn is redefined
         * with the extra arity (root redefinition is late-bound). */
        "(defn remove-xf [pred] (filter-xf (complement pred)))\n"
        "(defn take-while-xf [pred]\n"
        "  (fn [rf] (fn ([] (rf)) ([acc] (rf acc))\n"
        "             ([acc x] (if (pred x) (rf acc x) (reduced acc))))))\n"
        "(defn drop-while-xf [pred]\n"
        "  (fn [rf]\n"
        "    (let [dropping (volatile! true)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (if (and @dropping (pred x)) acc\n"
        "                     (do (vreset! dropping false) (rf acc x))))))))\n"
        "(defn map-indexed-xf [f]\n"
        "  (fn [rf]\n"
        "    (let [i (volatile! -1)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (rf acc (f (vswap! i inc) x)))))))\n"
        "(defn keep-indexed-xf [f]\n"
        "  (fn [rf]\n"
        "    (let [i (volatile! -1)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (let [v (f (vswap! i inc) x)]\n"
        "                   (if (nil? v) acc (rf acc v))))))))\n"
        "(defn dedupe-xf []\n"
        "  (fn [rf]\n"
        "    (let [prev (volatile! :clove/xf-none)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (let [p @prev]\n"
        "                   (vreset! prev x)\n"
        "                   (if (= p x) acc (rf acc x))))))))\n"
        "(defn interpose-xf [sep]\n"
        "  (fn [rf]\n"
        "    (let [started (volatile! false)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (if @started\n"
        "                   (let [r (rf acc sep)]\n"
        "                     (if (reduced? r) r (rf r x)))\n"
        "                   (do (vreset! started true) (rf acc x))))))))\n"
        "(defn partition-all-xf [n]\n"
        "  (fn [rf]\n"
        "    (let [buf (volatile! [])]\n"
        "      (fn ([] (rf))\n"
        "        ([acc] (let [b @buf\n"
        "                     acc (if (seq b) (unreduced (rf acc b)) acc)]\n"
        "                 (rf acc)))\n"
        "        ([acc x] (let [b (conj @buf x)]\n"
        "                   (if (= n (count b))\n"
        "                     (do (vreset! buf []) (rf acc b))\n"
        "                     (do (vreset! buf b) acc))))))))\n"
        "(defn partition-by-xf [f]\n"
        "  (fn [rf]\n"
        "    (let [buf (volatile! []) pv (volatile! :clove/xf-none)]\n"
        "      (fn ([] (rf))\n"
        "        ([acc] (let [b @buf\n"
        "                     acc (if (seq b) (unreduced (rf acc b)) acc)]\n"
        "                 (rf acc)))\n"
        "        ([acc x]\n"
        "         (let [v (f x) p @pv]\n"
        "           (vreset! pv v)\n"
        "           (if (or (= p :clove/xf-none) (= p v))\n"
        "             (do (vswap! buf conj x) acc)\n"
        "             (let [b @buf]\n"
        "               (vreset! buf [x])\n"
        "               (rf acc b)))))))))\n"
        "(def cat\n"
        "  (fn [rf]\n"
        "    (fn ([] (rf)) ([acc] (rf acc))\n"
        "      ([acc x] (loop [acc acc s (seq x)]\n"
        "                 (if s\n"
        "                   (let [r (rf acc (first s))]\n"
        "                     (if (reduced? r) r (recur r (next s))))\n"
        "                   acc))))))\n"
        "(def clove/map-impl map)\n"
        "(defn map\n"
        "  ([f] (map-xf f))\n"
        "  ([f c] (clove/map-impl f c))\n"
        "  ([f c1 c2] (clove/map-impl f c1 c2))\n"
        "  ([f c1 c2 & more]\n"        /* n-coll: (apply map list rows) transpose */
        "   (let [cs (cons c1 (cons c2 more))]\n"
        "     (lazy-seq (when (every? seq cs)\n"
        "                 (cons (apply f (map first cs))\n"
        "                       (apply map f (map rest cs))))))))\n"
        "(def clove/filter-impl filter)\n"
        "(defn filter ([pred] (filter-xf pred)) ([pred c] (clove/filter-impl pred c)))\n"
        "(defn remove ([pred] (remove-xf pred)) ([pred c] (clove/filter-impl (complement pred) c)))\n"
        "(def clove/take-impl take)\n"
        "(defn take ([n] (take-xf n)) ([n c] (clove/take-impl n c)))\n"
        "(def clove/drop-impl drop)\n"
        "(defn drop ([n] (drop-xf n)) ([n c] (clove/drop-impl n c)))\n"
        "(def clove/take-while-impl take-while)\n"
        "(defn take-while ([pred] (take-while-xf pred)) ([pred c] (clove/take-while-impl pred c)))\n"
        "(def clove/drop-while-impl drop-while)\n"
        "(defn drop-while ([pred] (drop-while-xf pred)) ([pred c] (clove/drop-while-impl pred c)))\n"
        "(def clove/keep-impl keep)\n"
        "(defn keep ([f] (keep-xf f)) ([f c] (clove/keep-impl f c)))\n"
        "(def clove/mapcat-impl mapcat)\n"
        "(defn mapcat\n"
        "  ([f] (mapcat-xf f))\n"
        "  ([f c] (clove/mapcat-impl f c))\n"
        "  ([f c1 c2 & more]\n"        /* lazy: works on infinite colls */
        "   (let [cs (cons c1 (cons c2 more))]\n"
        "     (lazy-seq (when (every? seq cs)\n"
        "                 (concat (apply f (map first cs))\n"
        "                         (apply mapcat f (map rest cs))))))))\n"
        "(def clove/map-indexed-impl map-indexed)\n"
        "(defn map-indexed ([f] (map-indexed-xf f)) ([f c] (clove/map-indexed-impl f c)))\n"
        "(def clove/keep-indexed-impl keep-indexed)\n"
        "(defn keep-indexed ([f] (keep-indexed-xf f)) ([f c] (clove/keep-indexed-impl f c)))\n"

        "(def clove/dedupe-impl dedupe)\n"
        "(defn dedupe ([] (dedupe-xf)) ([c] (clove/dedupe-impl c)))\n"
        "(def clove/interpose-impl interpose)\n"
        "(defn interpose ([sep] (interpose-xf sep)) ([sep c] (clove/interpose-impl sep c)))\n"
        "(defn partition-all ([n] (partition-all-xf n)) ([n c] (partition-all n n c))\n"
        "  ([n step c] (lazy-seq (when-let [s (seq c)]\n"
        "                          (cons (take n s) (partition-all n step (drop step s)))))))\n"
        "(def clove/partition-by-impl partition-by)\n"
        "(defn partition-by ([f] (partition-by-xf f)) ([f c] (clove/partition-by-impl f c)))\n"
        /* multi-coll transduce: step every coll in parallel, feeding the xform's
           reducing fn multiple inputs ((sequence (map conj) c1 c2) — meander). */
        "(defn clove/transduce-n [xform rf init colls]\n"
        "  (let [f (xform rf)]\n"
        "    (loop [acc init css colls]\n"
        "      (if (every? seq css)\n"
        "        (let [step (apply f acc (map first css))]\n"
        "          (if (reduced? step) (f (deref step)) (recur step (map rest css))))\n"
        "        (f acc)))))\n"
        "(defn sequence\n"
        "  ([c] (seq c))\n"
        "  ([xform c] (sequence*2 xform c))\n"
        "  ([xform c1 c2 & more] (seq (clove/transduce-n xform conj [] (list* c1 c2 more)))))\n"
        "(defn completing\n"
        "  ([f] (completing f identity))\n"
        "  ([f cf] (fn ([] (f)) ([x] (cf x)) ([x y] (f x y)))))\n"
        "(def clove/into-impl into)\n"
        "(defn into\n"
        "  ([] [])\n"
        "  ([to] to)\n"
        "  ([to from] (clove/into-impl to from))\n"
        "  ([to xform from]\n"
        "   (if (and (clove/editable? to) (not (clove/queue? to)))\n"
        "     (let [mt (meta to)\n"
        "           rf (fn ([t] (let [r (persistent! t)] (if mt (with-meta r mt) r))) ([t x] (conj! t x)))]\n"
        "       (transduce xform rf (transient to) from))\n"
        "     (transduce xform conj to from))))\n"
        "(defn reductions\n"
        "  ([f coll] (lazy-seq (if-let [s (seq coll)]\n"
        "                        (reductions f (first s) (rest s))\n"
        "                        (list (f)))))\n"
        "  ([f init coll]\n"
        "   (if (reduced? init)\n"
        "     (list (unreduced init))\n"
        "     (cons init (lazy-seq (when-let [s (seq coll)]\n"
        "                            (reductions f (f init (first s)) (rest s))))))))\n"
        "(defn take-nth-xf [n]\n"
        "  (fn [rf]\n"
        "    (let [i (volatile! -1)]\n"
        "      (fn ([] (rf)) ([acc] (rf acc))\n"
        "        ([acc x] (if (zero? (mod (vswap! i inc) n)) (rf acc x) acc))))))\n"
        "(defn take-nth\n"
        "  ([n] (take-nth-xf n))\n"
        "  ([n coll] (lazy-seq (when-let [s (seq coll)]\n"
        "                        (cons (first s) (take-nth n (drop n s)))))))\n"
        /* single-threaded: same results, no parallelism. A throw surfaces
           wrapped, as from the JVM's future deref. */
        "(defn pmap [f & colls]\n"
        "  (apply map (fn [& xs] (try (apply f xs) (catch Throwable e (throw (clove/execution-exception e))))) colls))\n"
        /* peek/pop on maps: priority-map semantics — the entry with the
         * smallest value. O(n) scan; backs clojure.data.priority-map. */
        "(def clove/peek-impl peek)\n"
        "(defn peek [c]\n"
        "  (cond\n"
        "    (clove/dt-method 'peek c) ((clove/dt-method 'peek c) c)\n"
        "    (map? c) (when (seq c) (apply min-key second (seq c)))\n"
        "    (clove/queue? c) (first c)\n"            /* queue: FIFO front */
        "    :else (clove/peek-impl c)))\n"
        "(def clove/pop-impl pop)\n"
        "(defn pop [c]\n"
        "  (cond\n"
        "    (clove/dt-method 'pop c) ((clove/dt-method 'pop c) c)\n"
        "    (map? c) (dissoc c (first (peek c)))\n"
        "    (clove/queue? c) (if (seq c) (with-meta (subvec c 1) (meta c)) c)\n"
        "    :else (clove/pop-impl c)))\n");
    /* Tier 3: multimethods, minimal protocols, records — pure prelude. */
    clove_eval_string(e,
        "(def clove/multi-tables (atom {}))\n"
        /* Multimethod tables are keyed by the BARE method name (no namespace) —
           the model deftype/extend-type/reify/protocol-vectors already use. This
           is what lets a (defmulti add ..) in one ns and a (defmethod g/add ..)
           in another (via the g alias, e.g. Emmy's emmy.generic vs emmy.numbers)
           share a table: both normalize to `add`. */
        "(defn clove/mmk [s] (if (symbol? s) (symbol (name s)) s))\n"
        /* deftype protocol methods live in a SEPARATE registry the special
           invoke/deref dispatch reads, so a library redefining a method name as
           a defmulti (which resets multi-tables for that name) can't wipe them. */
        "(def clove/deftype-methods (atom {}))\n"
        "(defn clove/reg-method! [mname tkw f]\n"
        "  (clove/note-method! mname)\n"
        "  (swap! clove/multi-tables update mname assoc tkw f)\n"
        "  (swap! clove/deftype-methods update mname assoc tkw f))\n"
        /* ── java.time / java.util.UUID / java class-key shims ──
           Instants are {:clove/type :Instant :ms epoch-millis}; formatting uses
           Hinnant's civil_from_days. Class names are def'd to the keyword that
           (type instance) reports, so ported libraries' top-level
           (extend Cls Proto {..}) forms resolve and dispatch. */
        "(defn clove/civil-from-ms* [ms]\n"
        "  (let [days0 (quot ms 86400000) rem0 (- ms (* days0 86400000))\n"
        "        days (if (neg? rem0) (dec days0) days0)\n"
        "        msod (if (neg? rem0) (+ rem0 86400000) rem0)\n"
        "        z (+ days 719468)\n"
        "        era (quot (if (neg? z) (- z 146096) z) 146097)\n"
        "        doe (- z (* era 146097))\n"
        "        yoe (quot (+ (- doe (quot doe 1460)) (- (quot doe 36524) (quot doe 146096))) 365)\n"
        "        y (+ yoe (* era 400))\n"
        "        doy (- doe (- (+ (* 365 yoe) (quot yoe 4)) (quot yoe 100)))\n"
        "        mp (quot (+ (* 5 doy) 2) 153)\n"
        "        d (inc (- doy (quot (+ (* 153 mp) 2) 5)))\n"
        "        m (+ mp (if (< mp 10) 3 -9))]\n"
        "    [(if (<= m 2) (inc y) y) m d msod]))\n"
        "(defn clove/instant-iso* [ms]\n"
        "  (let [[y m d msod] (clove/civil-from-ms* ms)\n"
        "        sec (quot msod 1000) frac (rem msod 1000)\n"
        "        hh (quot sec 3600) mi (quot (rem sec 3600) 60) ss (rem sec 60)]\n"
        "    (if (zero? frac)\n"
        "      (format \"%04d-%02d-%02dT%02d:%02d:%02dZ\" y m d hh mi ss)\n"
        "      (format \"%04d-%02d-%02dT%02d:%02d:%02d.%03dZ\" y m d hh mi ss frac))))\n"
        "(def java.time.Instant :Instant)\n"
        "(defn java.time.Instant/now [] {:clove/type :Instant :ms (quot (clove/now-us*) 1000)})\n"
        "(defn java.time.Instant/ofEpochMilli [ms] {:clove/type :Instant :ms (long ms)})\n"
        "(clove/reg-method! 'toEpochMilli :Instant (fn [this] (:ms this)))\n"
        "(clove/reg-method! 'getEpochSecond :Instant (fn [this] (quot (:ms this) 1000)))\n"
        "(clove/reg-method! 'toString :Instant (fn [this] (clove/instant-iso* (:ms this))))\n"
        "(def java.time.format.DateTimeFormatter :DateTimeFormatter)\n"
        "(def java.time.format.DateTimeFormatter/ISO_INSTANT {:clove/type :DateTimeFormatter :kind :iso-instant})\n"
        "(def java.util.Date :Date)\n"
        "(defn java.util.Date. ([] {:clove/type :Date :ms (quot (clove/now-us*) 1000)})\n"
        "                      ([ms] {:clove/type :Date :ms (long ms)}))\n"
        "(clove/reg-method! 'toInstant :Date (fn [this] {:clove/type :Instant :ms (:ms this)}))\n"
        "(clove/reg-method! 'getTime :Date (fn [this] (:ms this)))\n"
        "(clove/reg-method! 'toString :Date (fn [this] (clove/instant-iso* (:ms this))))\n"
        "(def java.sql.Date :SqlDate)\n"
        "(def java.util.UUID :UUID)\n"
        "(defn java.util.UUID/randomUUID [] (random-uuid))\n"
        "(defn java.util.UUID/fromString [s] (or (parse-uuid s) (throw (IllegalArgumentException. (str \"Invalid UUID string: \" s)))))\n"
        "(clove/reg-method! 'toString :UUID (fn [this] (:s this)))\n"
        "(defn UUID/randomUUID [] (random-uuid))\n"
        "(defn class [x] (or (clove/ex-class* x) (type x)))\n"
        "(def java.lang.CharSequence :java.lang.CharSequence)\n"
        "(derive :string :java.lang.CharSequence)\n"
        "(def clojure.lang.Named :clojure.lang.Named)\n"
        "(derive :keyword :clojure.lang.Named) (derive :symbol :clojure.lang.Named)\n"
        "(def java.lang.Double :double) (def java.lang.Long :int) (def java.lang.Integer :int)\n"
        "(def java.lang.Boolean :boolean) (def java.lang.Byte :int) (def java.lang.Short :int)\n"
        "(def java.lang.Float :double) (def java.lang.Character :char)\n"
        "(def java.math.BigInteger :bigint) (def clojure.lang.BigInt :bigint)\n"
        "(def java.math.BigDecimal :BigDecimal)\n"
        "(def clojure.lang.Ratio :ratio)\n"
        "(defn class? [x] (keyword? x))   ; classes are type keywords here\n"
        "(defn macroexpand [form]\n"
        "  (let [e (macroexpand-1 form)]\n"
        "    (if (= e form) form (recur e))))\n"
        /* IPersistentMap instance methods — meander's compiled matchers call
           these directly */
        "(defn .without [m k] (dissoc m k))\n"
        "(defn .entryAt [m k] (find m k))\n"
        "(defn clove/reader-content* [x]\n"
        "  (cond (string? x) x\n"
        "        (and (map? x) (= :java.io.Reader (:clove/type x))) (:s (deref (:rdr x)))\n"
        "        (and (map? x) (= :LineReader (:clove/type x))) (str/join \"\\n\" (deref (:lines x)))\n"
        "        (and (map? x) (= :StringBuilder (:clove/type x))) (str x)\n"
        "        :else (str x)))\n"
        "(defn java.io.BufferedReader. [x]\n"
        "  {:clove/type :LineReader :lines (atom (str/split-lines (clove/reader-content* x)))})\n"
        "(clove/reg-method! 'readLine :LineReader\n"
        "  (fn [this]\n"
        "    (let [ls (deref (:lines this))]\n"
        "      (when (seq ls)\n"
        "        (swap! (:lines this) rest)\n"
        "        (first ls)))))\n"
        "(def clojure.lang.ILookup :clove/ILookup)\n"
        "(derive :map :clove/ILookup) (derive :vector :clove/ILookup)\n"
        "(derive :set :clove/ILookup) (derive :sorted-map :clove/ILookup)\n"
        "(def java.util.Collection :java.util.Collection)\n"
        "(derive :vector :java.util.Collection) (derive :list :java.util.Collection)\n"
        "(derive :set :java.util.Collection) (derive :lazy-seq :java.util.Collection)\n"
        /* specter's extend-protocol clauses (bring-up 2026-08-27): List/Set,
           the sorted collections' concrete classes, IReduce, IRecord (every
           defrecord derives it), transients. MapEntry stays an inert
           placeholder — clove map entries are plain vectors, and mapping it
           to :vector would let a MapEntry clause clobber a sibling
           IPersistentVector clause in the same extend-protocol. */
        "(def java.util.List :java.util.List) (def java.util.Set :java.util.Set)\n"
        "(doseq [t [:vector :list :lazy-seq]] (derive t :java.util.List))\n"
        "(derive :set :java.util.Set) (derive :sorted-set :java.util.Set)\n"
        "(derive :sorted-set :java.util.Collection) (derive :sorted-map :java.util.Map)\n"
        "(def clojure.lang.PersistentTreeMap :sorted-map) (def clojure.lang.PersistentTreeSet :sorted-set)\n"
        "(doseq [c [:clojure.lang.IPersistentMap :clojure.lang.Associative :clojure.lang.Sorted\n"
        "           :clojure.lang.IPersistentCollection :clojure.lang.Seqable :java.lang.Iterable]]\n"
        "  (derive :sorted-map c))\n"
        "(doseq [c [:clojure.lang.IPersistentSet :clojure.lang.Sorted :clojure.lang.IPersistentCollection\n"
        "           :clojure.lang.Seqable :java.lang.Iterable]] (derive :sorted-set c))\n"
        "(def clojure.lang.Sorted :clojure.lang.Sorted)\n"
        "(def clojure.lang.IReduce :clojure.lang.IReduce) (def clojure.lang.IReduceInit :clojure.lang.IReduce)\n"
        "(doseq [t [:vector :list :lazy-seq :map :set :sorted-map :sorted-set]] (derive t :clojure.lang.IReduce))\n"
        "(def clojure.lang.IRecord :clojure.lang.IRecord)\n"
        "(def clojure.lang.ITransientVector :transient-vector) (def clojure.lang.ITransientCollection :transient-vector)\n"
        "(def clojure.lang.Cons :list)\n"
        "(def clojure.lang.MapEntry :clojure.lang.MapEntry)\n"
        "(defn clojure.lang.MapEntry. [k v] [k v])\n"
        "(def java.util.concurrent.atomic.AtomicInteger :AtomicInteger)\n"
        "(def java.util.concurrent.atomic.AtomicLong :AtomicLong)\n"
        /* boxed-number instance methods (Double.isInfinite etc.) as global
           dot-fns — plain doubles/ints aren't tagged maps, so these dispatch
           as ordinary functions */
        "(defn Math/min [a b] (min a b)) (defn Math/max [a b] (max a b))\n"
        "(defn Long/valueOf [s] (or (parse-long s) (throw (NumberFormatException. (str \"For input string: \\\"\" s \"\\\"\")))))\n"
        "(defn Integer/toHexString [n] (format \"%x\" n))\n"
        "(defn Long/toHexString [n] (format \"%x\" n))\n"
        "(defn Double/valueOf [s] (or (parse-double s) (throw (NumberFormatException. (str \"For input string: \\\"\" s \"\\\"\")))))\n"
        "(defn EOFException. [msg] (clove/ex-typed* :EOFException (ex-info msg {:type :eof})))\n"
        "(def clove/compiler-specials*\n"
        "  ;; the JVM compiler's special-form table (riddley walks against it):\n"
        "  ;; a map of special symbols -> truthy is all consumers look for\n"
        "  (zipmap '[def loop* recur if case* let* letfn* do fn* quote var\n"
        "            clojure.core/import* . set! deftype* reify* try throw\n"
        "            monitor-enter monitor-exit catch finally new &]\n"
        "          (repeat true)))\n"
        "(defn clojure.lang.Compiler/specials [] clove/compiler-specials*)\n"
        "(defn .close [o] (if-let [m (clove/dt-method 'close o)] (m o) nil))\n"
        "(defmacro with-open\n"
        "  \"Binds, evaluates body, .closes the bindings in reverse order (finally).\"\n"
        "  [bindings & body]\n"
        "  (if (empty? bindings)\n"
        "    (cons 'do body)\n"
        "    (list 'let (vec (take 2 bindings))\n"
        "          (list 'try\n"
        "                (cons 'with-open (cons (vec (drop 2 bindings)) body))\n"
        "                (list 'finally (list '.close (first bindings)))))))\n"
        "(defmacro new\n"
        "  \"(new Cls args*) => (Cls. args*) — clove constructors are dot-suffixed fns.\"\n"
        "  [cls & args]\n"
        "  (cons (symbol (str cls \".\")) args))\n"
        "(defn .isInfinite [x] (or (= x ##Inf) (= x ##-Inf)))\n"
        "(defn .isNaN [x] (clove/nan?* x))\n"
        "(defn .doubleValue [x] (double x))\n"
        "(defn .longValue [x] (long x))\n"
        "(defn .intValue [x] (int x))\n"
        /* Clojure signature: (defmulti name docstring? attr-map? dispatch-fn
           & options). Skip a leading docstring/attr-map; the next form is the
           dispatch fn; remaining key-vals are options (we honour :default). */
        "(defmacro defmulti [name & args]\n"
        /* a library's table key is ns-qualified: meander's match IR and
           substitute namespaces each (defmulti compile* ...). Protocol methods
           keep the bare name, which deftype/extend register under. */
        "  (let [key (if (or (namespace name) (:clove/protocol (meta name)) (#{\"\" \"user\"} (str *ns*))) (clove/mmk name) (symbol (str *ns*) (str name)))\n"
        "        args (if (string? (first args)) (rest args) args)\n"
        "        args (if (map? (first args)) (rest args) args)\n"
        "        dispatch (first args)\n"
        "        opts (apply hash-map (rest args))\n"
        "        default (get opts :default :default)]\n"
        /* preserve any methods already registered under this name: clove's flat
           globals share the table between deftype protocol methods and a later
           (defmulti same-name) a library may declare (e.g. SCI redefining deref);
           resetting would wipe deftype deref/invoke/etc. methods. */
        "  `(do (swap! clove/multi-tables update '~key (fn [t#] (or t# {})))\n"
        "       (def ~name\n"
        "         (with-meta\n"   /* carry the table key so (defmethod multifn ..) on a
                                  * runtime multimethod value can find it (Emmy defunary) */
        "         (let [d# ~dispatch]\n"
        "           (fn [& args#]\n"
        "             (let [t# (get @clove/multi-tables '~key)\n"
        "                   dv# (apply d# args#)\n"
        "                   m# (or (get t# dv#)\n"
        "                          (clove/multi-find t# dv# (get (deref clove/multi-prefs) '~key))\n"
        "                          (get t# ~default))]\n"
        "               (if m#\n"
        "                 (apply m# args#)\n"
        "                 (throw (IllegalArgumentException. (str \"No method in \" '~name\n"
        "                                      \" for \" (pr-str dv#))))))))\n"
        "         {:clove/mm-key '~key})))))\n"
        "(defmacro defmethod [name dval params & body]\n"
        "  (do\n"
        /* skip a host-class dispatch value (dotted / $-inner-class) that clove
           can't resolve — it would never match anyway; bare typos still error */
        "  (if (and (symbol? dval)\n"
        "           (or (str/includes? (str dval) \".\") (str/includes? (str dval) \"$\"))\n"
        "           (not (clove/resolve-maybe (str dval))))\n"
        "    nil\n"
        /* Clojure evaluates the multifn (so it can be a runtime value, e.g. Emmy's
       defunary passes the multimethod as a fn arg). Read its table key from the
       dispatch fn's metadata; fall back to the literal name for a plain symbol. */
    "    `(let [mm# ~name\n"
        "           key# (or (:clove/mm-key (meta mm#)) (clove/mmk '~name))]\n"
        "       (swap! clove/multi-tables update key# assoc ~dval (fn ~params ~@body))\n"
        "       mm#))))\n"
        /* multimethod API. The table key lives in the multifn's :clove/mm-key
           meta (set by defmulti/read by defmethod) — introspection must use the
           SAME key, not (clove/mmk mm) on the fn value (which differs). */
        "(defn clove/mm-key [mm] (or (:clove/mm-key (meta mm)) (clove/mmk mm)))\n"
        "(def clove/multi-prefs (atom {}))\n"
        "(defn prefer-method [mm x y]\n"
        "  (swap! clove/multi-prefs update (clove/mm-key mm)\n"
        "         (fn [p] (update (or p {}) x (fn [s] (conj (or s #{}) y))))) mm)\n"
        "(defn prefers [mm] (get @clove/multi-prefs (clove/mm-key mm) {}))\n"
        "(defn remove-method [mm dval] (swap! clove/multi-tables update (clove/mm-key mm) dissoc dval) mm)\n"
        "(defn remove-all-methods [mm] (swap! clove/multi-tables assoc (clove/mm-key mm) {}) mm)\n"
        "(defn get-method [mm dval] (get (get @clove/multi-tables (clove/mm-key mm)) dval))\n"
        "(defn methods [mm] (get @clove/multi-tables (clove/mm-key mm)))\n"
        /* print-method/print-dup: Clojure printing multimethods libraries extend
           (clove prints via print_to; these just need to exist + be defmethod-able) */
        "(defmulti print-method (fn [x & _] (type x)))\n"
        "(defmulti print-dup (fn [x & _] (type x)))\n"
        /* minimal clojure.pprint: simple-dispatch is a multimethod libraries
           (defmethod ..) on to customize printing; pprint just prints. */
        "(defmulti clojure.pprint/simple-dispatch type)\n"
        "(defmethod clojure.pprint/simple-dispatch :default [x] (pr x))\n"
        "(defn clojure.pprint/pprint [x & _] (prn x))\n"
        "(def clojure.pprint/*print-right-margin* 72)\n"
        /* protocols: each method dispatches on (type (first args)) */
        /* drop an optional protocol docstring (and any non-list sig); each method
           sig is (name [args].. doc?), so only `name` matters for the defmulti */
        "(defmacro defprotocol [pname & sigs]\n"
        "  (let [sigs (filter list? sigs)]\n"
        "  `(do ~@(map (fn [sig]\n"
        "                (let [m (first sig)]\n"
        "                  `(defmulti ~(vary-meta m assoc :clove/protocol true) (fn [& args#] (type (first args#))))))\n"
        "              sigs)\n"
        "       (def ~pname '~(mapv first sigs)))))\n"
        /* definterface: clove has no host interfaces — bind the name to a type
           keyword so deftype/instance?/extend references to it resolve. */
        "(defmacro definterface [iname & sigs] `(def ~iname ~(keyword (str iname))))\n"
        "(defmacro extend-type [t & impls]\n"
        /* Skip interleaved protocol-name symbols (Clojure syntax: (extend-type
           T Proto (m [this] ..) ..)); clove dispatches per method. A keyword type
           (clove-native, e.g. :string) dispatches directly; a symbol type (host
           class / deftype name) is resolved to its dispatch value at runtime and
           SKIPPED if unresolved — so extensions to classes/protocol-interfaces
           clove lacks are quietly ignored rather than erroring. */
        /* group arities by method name so a multi-arity protocol method
           (e.g. IFn invoke) becomes one multi-arity fn, not colliding entries */
        "  (let [ms (filter list? impls)\n"
        "        groups (vals (group-by first ms))]\n"
        /* nil is a real dispatch value ((type nil) => nil), so (extend-type nil ..)
           — core.logic extends nil for IBind/IMPlus/ITake — registers under it. */
        "    (if (or (keyword? t) (nil? t))\n"
        "      `(do ~@(map (fn [g]\n"
        "                    (let [m (first (first g))\n"
        "                          arities (mapcat (fn [form] (if (vector? (second form))\n"
        "                                                       [`(~(vec (second form)) ~@(drop 2 form))]\n"
        "                                                       (map (fn [a] `(~(vec (first a)) ~@(rest a))) (rest form)))) g)]\n"
        "                      `(clove/reg-method! '~m ~t (fn ~@arities))))\n"
        "                  groups))\n"
        "      `(when-let [tv# (clove/resolve-maybe '~t)]\n"
        "         ~@(map (fn [g]\n"
        "                  (let [m (first (first g))\n"
        "                        arities (mapcat (fn [form] (if (vector? (second form))\n"
        "                                                     [`(~(vec (second form)) ~@(drop 2 form))]\n"
        "                                                     (map (fn [a] `(~(vec (first a)) ~@(rest a))) (rest form)))) g)]\n"
        "                    `(clove/reg-method! '~m tv# (fn ~@arities))))\n"
        "                groups)))))\n"
        /* (extend-protocol P T1 (m [x] ...) (m2 [x] ...) T2 (m [x] ...)) —
           grouped by TYPE; expands to one extend-type per type. The protocol
           name is ignored (clove methods dispatch globally on type). */
        "(defmacro extend-protocol [p & specs]\n"
        "  (let [groups (loop [s specs acc [] cur nil]\n"
        "                 (cond\n"
        "                   (empty? s) (if cur (conj acc cur) acc)\n"
        "                   (list? (first s))\n"            /* method impl -> current group */
        "                     (recur (rest s) acc (conj cur (first s)))\n"
        "                   :else\n"                        /* a type symbol/keyword -> new group */
        "                     (recur (rest s) (if cur (conj acc cur) acc) [(first s)])))]\n"
        "    `(do ~@(map (fn [g] `(extend-type ~(first g) ~@(rest g))) groups))))\n"
        /* (extend AType AProtocol {:method (fn [this ..] ..) ..} ..) — the
           low-level extend fn. Registers each method-map entry as a method on
           AType (dispatch value); the protocol arg is ignored. */
        "(defn extend [t & proto+maps]\n"
        "  (doseq [pm (partition 2 proto+maps)]\n"
        "    (doseq [e (second pm)]\n"
        "      (swap! clove/multi-tables update (symbol (name (first e))) assoc t (second e)))))\n"
        /* A type satisfies a protocol if it participates in it. clove tracks
           per-method registration, so test whether x's type implements ANY of
           the protocol's methods — a reify/extend may legally omit some (they'd
           throw only if called), and `every?` would wrongly reject it. */
        "(defn satisfies? [proto x]\n"
        "  (boolean (some (fn [m] (let [t (get @clove/multi-tables (clove/mmk m))]\n"
        "                          (or (contains? t (type x)) (some? (clove/multi-find t (type x))))))\n"
        "                proto)))\n"
        /* records: maps tagged with :clove/type */
        /* defrecord: like deftype but immutable (fields are direct values, no
           atoms) and with both ->R (positional) and map->R (from a map) ctors.
           Protocol method bodies are field-rewritten and registered like
           deftype's. */
        "(defmacro defrecord [rname fields & specs]\n"
        "  (let [kw    (keyword (str rname))\n"
        "        fsyms (vec fields)\n"
        "        fset  (set fsyms)\n"
        "        ms    (filter list? specs)\n"
        "        _     (doseq [m ms] (clove/note-method! (first m)))\n"
        "        kvs   (mapcat (fn [s] [(keyword (str s)) s]) fsyms)]\n"
        "    `(do\n"
        "       (def ~rname ~kw)\n"
        "       (swap! clove/record-types conj ~kw)\n"   /* records ARE maps; deftypes aren't */
        "       (derive ~kw :clojure.lang.IRecord)\n"
        "       (defn ~(symbol (str \"->\" rname)) ~fsyms (hash-map :clove/type ~kw ~@kvs))\n"
        "       (def ~(symbol (str rname \".\")) ~(symbol (str \"->\" rname)))\n"
        "       (defn ~(symbol (str \"map->\" rname)) [m]\n"   /* absent fields are nil, as on the JVM */
        "         (into (~(symbol (str \"->\" rname)) ~@(repeat (count fsyms) nil)) m))\n"
        "       ~@(map (fn [g]\n"
        "                (let [mn (first g)\n"
        "                      arities (map (fn [m]\n"
        "                                     (let [oparams (vec (second m)) othis (first oparams)\n"
        "                                           this (if (= othis '_) (gensym \"this\") othis)\n"
        "                                           params (assoc oparams 0 this)\n"
        "                                           body (map (fn [x] (clove/deftype-walk x fset #{} this)) (drop 2 m))]\n"
        "                                       `(~params ~@body)))\n"
        "                                   (second g))]\n"
        "                  `(clove/reg-method! '~mn ~kw (fn ~@arities))))\n"
        "              (group-by first ms))\n"
        "       ~kw)))\n"
        /* delay/force: a deftype whose IDeref forces the thunk once, memoized
           (clove's deref dispatch handles @d). Defined here — after multi-tables
           and the deftype machinery exist. */
        "(deftype CloveDelay [^:unsynchronized-mutable f ^:unsynchronized-mutable v]\n"
        "  clojure.lang.IDeref\n"
        "  (deref [_] (when f (set! v (f)) (set! f nil)) v))\n"
        "(defmacro delay [& body] `(CloveDelay. (fn [] ~@body) nil))\n"
        "(defn delay? [x] (= :CloveDelay (type x)))\n"
        "(defn force [x] (if (= :CloveDelay (type x)) (deref x) x))\n"
        "(defn record? [x]\n"
        "  (and (map? x) (contains? (deref clove/record-types) (get x :clove/type))))\n"
        /* reify: a form's type keyword t is fixed at macroexpand time, so EVERY
           instance of one (reify ..) form shares t. Methods must therefore live
           PER INSTANCE (in :clove/impls), not in the global method table keyed by
           t — else a second instance's methods clobber the first's. We register
           one delegating dispatch method per (proto-method, t) that forwards to
           the receiver's own impl, and store each instance's closures in it. */
        "(defn clove/reg-reify-method! [mname t]\n"
        "  (clove/note-method! mname)\n"
        "  (when-not (contains? (get (deref clove/multi-tables) mname) t)\n"
        "    (swap! clove/multi-tables update mname\n"
        "           (fn [tb] (assoc (or tb {}) t\n"
        "                       (fn [& args] (apply (get (:clove/impls (first args)) mname) args)))))))\n"
        /* same-name clauses (e.g. IReduce's 2- and 3-arg `reduce`) become ONE
           multi-arity fn, as deftype does — a plain hash-map kept only the last */
        "(defmacro reify [& clauses]\n"
        "  (let [t (keyword (str (gensym)))\n"
        "        ms (filter list? clauses)\n"
        "        groups (reduce (fn [acc m] (update acc (first m) (fn [v] (conj (or v []) m)))) {} ms)\n"
        "        _ (doseq [m (keys groups)] (clove/note-method! m))\n"
        "        regs (map (fn [mname] (list 'clove/reg-reify-method! (list 'quote mname) t)) (keys groups))\n"
        "        impls (mapcat (fn [[mname cs]]\n"
        "                        (list (list 'quote mname)\n"
        "                              (cons 'fn (map (fn [m] (cons (vec (second m)) (drop 2 m))) cs))))\n"
        "                      groups)\n"
        "        inst (list 'hash-map :clove/type t :clove/impls (cons 'hash-map impls))]\n"
        "    (concat (list 'do) regs (list inst))))\n");
    /* Tier 3.5: the fiber scheduler + Clojure's blocking concurrency API.
     * One shared cooperative scheduler (ready queue of thunks, timer wheel,
     * fd-park table) that futures, promises, Thread/sleep, csp.clj and
     * clojure.core.async all pump — so a main-thread (deref fut) runs parked
     * go blocks and a <!! runs pending futures. Janet's ev/ model: blocking
     * ops park the current fiber when inside one, and drive the loop when on
     * the main thread. Defined after deftype (promise/future are deftypes). */
    clove_eval_string(e,
        "(def ^:dynamic fiber/*self* nil)\n"   /* coroutine currently running */
        /* queue of ready 0-arg thunks: [front-seq back-vector]. Pop from the
           front; when it runs dry the back becomes the new front. O(1) amortized
           (popping a vector with subvec copied it: O(n^2) for n futures). */
        "(def fiber/ready (atom [nil []]))\n"
        "(def fiber/timers (atom []))\n"       /* vector of [deadline-ms wake-fn] */
        "(def fiber/io-waiters (atom []))\n"   /* vector of {:fd :ev :co} */
        "(defn fiber/dispatch! [thunk]\n"
        "  (swap! fiber/ready (fn [q] [(nth q 0) (conj (nth q 1) thunk)])) nil)\n"
        "(defn fiber/schedule! [co v]\n"
        "  (fiber/dispatch!\n"
        "    (fn [] (when (coro/alive? co)\n"
        "             (binding [fiber/*self* co] (coro/resume co v))))))\n"
        "(defn fiber/spawn! [thunk] (let [co (coro/new thunk)] (fiber/schedule! co nil) co))\n"
        "(defn fiber/timer! [deadline wake] (swap! fiber/timers conj [deadline wake]) nil)\n"
        "(defn fiber/run-one! []\n"
        "  (let [q (deref fiber/ready)\n"
        "        f (or (nth q 0) (seq (nth q 1)))]\n"
        "    (when f\n"
        "      (reset! fiber/ready [(next f) (if (nth q 0) (nth q 1) [])])\n"
        "      ((first f))\n"
        "      true)))\n"
        "(defn fiber/fire-timers! []\n"
        "  (let [now (clove/now-ms*)\n"
        "        due (filterv (fn [t] (<= (first t) now)) (deref fiber/timers))]\n"
        "    (when (seq due)\n"
        "      (swap! fiber/timers (fn [ts] (filterv (fn [t] (> (first t) now)) ts)))\n"
        "      (doseq [t due] ((second t)))\n"
        "      true)))\n"
        "(defn fiber/next-deadline []\n"
        "  (let [ts (deref fiber/timers)] (when (seq ts) (reduce min (map first ts)))))\n"
        /* poll the parked fds, bounded by the nearest timer (block forever if
           only I/O is pending); wake every fiber whose fd is ready. */
        "(defn fiber/io-poll! []\n"
        "  (let [ws (deref fiber/io-waiters)]\n"
        "    (when (seq ws)\n"
        "      (let [nd (fiber/next-deadline)\n"
        "            tmo (if nd (long (max 0 (- nd (clove/now-ms*)))) -1)\n"
        "            revents (clove/poll-fds* (mapv :fd ws) (mapv :ev ws) tmo)\n"
        "            kept (atom [])]\n"
        "        (dotimes [i (count ws)]\n"
        "          (let [w (nth ws i)]\n"
        "            (if (pos? (bit-and (nth revents i) (:ev w)))\n"
        "              (fiber/schedule! (:co w) nil)\n"
        "              (swap! kept conj w))))\n"
        "        (reset! fiber/io-waiters (deref kept))\n"
        "        true))))\n"
        "(defn fiber/park-io! [fd ev]\n"
        "  (swap! fiber/io-waiters conj {:fd fd :ev ev :co fiber/*self*})\n"
        "  (coro/yield nil))\n"
        "(defn fiber/idle! []\n"               /* nothing runnable: sleep till nearest timer */
        "  (when-let [nd (fiber/next-deadline)]\n"
        "    (clove/sleep-ms* (max 0 (- nd (clove/now-ms*))))\n"
        "    true))\n"
        /* one scheduler step; false only when NOTHING can ever make progress */
        "(defn fiber/pump! []\n"
        "  (or (fiber/run-one!) (fiber/fire-timers!) (fiber/io-poll!) (fiber/idle!) false))\n"
        "(defn fiber/sleep! [ms]\n"            /* park the current fiber for ms */
        "  (let [self fiber/*self*]\n"
        "    (fiber/timer! (+ (clove/now-ms*) ms) (fn [] (fiber/schedule! self nil)))\n"
        "    (coro/yield nil)))\n"
        /* one-shot wake for the current fiber: registered with several sources
           (a promise's waiter list AND a timeout timer) — first to fire wins */
        "(defn fiber/waker []\n"
        "  (let [done (atom false) self fiber/*self*]\n"
        "    (fn [] (when-not (deref done) (reset! done true) (fiber/schedule! self nil)))))\n"
        /* ── pending cells: the shared engine under promise and future ── */
        "(defn clove/pending* [] (atom {:realized false :val nil :err nil :waiters []}))\n"
        "(defn clove/pending-realize! [state v err]\n"
        "  (let [s (deref state)]\n"
        "    (when-not (:realized s)\n"
        "      (swap! state assoc :realized true :val v :err err :waiters [])\n"
        "      (doseq [w (:waiters s)] (w))\n"
        "      true)))\n"
        /* blocking deref: in a fiber, park on the waiter list; on the main
           thread, drive the scheduler until delivered (or provably stuck). */
        "(defn clove/pending-await [state what]\n"
        "  (loop []\n"
        "    (let [s (deref state)]\n"
        "      (cond\n"
        "        (:realized s) (if (:err s) (throw (:err s)) (:val s))\n"
        "        fiber/*self* (do (swap! state update :waiters conj (fiber/waker))\n"
        "                         (coro/yield nil) (recur))\n"
        "        (fiber/pump!) (recur)\n"
        "        :else (throw (ex-info (str \"deref: deadlock - nothing can deliver this \" what) {}))))))\n"
        "(defn clove/pending-await-tmo [state ms tval]\n"
        "  (let [deadline (+ (clove/now-ms*) ms)]\n"
        "    (if fiber/*self*\n"
        "      (loop [armed false]\n"
        "        (let [s (deref state)]\n"
        "          (cond\n"
        "            (:realized s) (if (:err s) (throw (:err s)) (:val s))\n"
        "            (or armed (>= (clove/now-ms*) deadline)) tval\n"
        "            :else (let [w (fiber/waker)]\n"
        "                    (swap! state update :waiters conj w)\n"
        "                    (fiber/timer! deadline w)\n"
        "                    (coro/yield nil)\n"
        "                    (recur true)))))\n"
        "      (do (fiber/timer! deadline (fn [] nil))\n"   /* bound the idle sleep */
        "          (loop []\n"
        "            (let [s (deref state)]\n"
        "              (cond\n"
        "                (:realized s) (if (:err s) (throw (:err s)) (:val s))\n"
        "                (>= (clove/now-ms*) deadline) tval\n"
        "                :else (do (fiber/pump!) (recur)))))))))\n"
        /* ── promise / future (Clojure API, cooperative semantics) ── */
        "(deftype ClovePromise [state]\n"
        "  clojure.lang.IDeref\n"
        "  (deref [_] (clove/pending-await state \"promise\"))\n"
        "  (clove/deref-timeout [_ ms tval] (clove/pending-await-tmo state ms tval)))\n"
        "(defn promise [] (ClovePromise. (clove/pending*)))\n"
        "(defn deliver [p v]\n"
        "  (if (and (map? p) (= :ClovePromise (:clove/type p)))\n"
        "    (when (clove/pending-realize! (:state p) v nil) p)\n"   /* nil if already delivered */
        "    (do (reset! p v) p)))\n"                               /* legacy atom-as-promise */
        /* deref of a failed future throws an ExecutionException wrapping the
           original, as on the JVM: the message is (str cause), ex-data is nil */
        "(defn clove/execution-exception [e]\n"
        "  (clove/ex-typed* :ExecutionException (ex-info (str e) nil e)))\n"
        "(deftype CloveFuture [state]\n"
        "  clojure.lang.IDeref\n"
        "  (deref [_] (clove/pending-await state \"future\"))\n"
        "  (clove/deref-timeout [_ ms tval] (clove/pending-await-tmo state ms tval)))\n"
        "(defn future-call [f]\n"
        "  (let [f (bound-fn* f) state (clove/pending*)]\n"
        "    (fiber/spawn!\n"
        "      (fn []\n"
        "        (if (:cancelled (deref state))\n"
        "          (clove/pending-realize! state nil (ex-info \"future cancelled\" {:clove/cancelled true}))\n"
        "          (do (swap! state assoc :started true)\n"
        "              (try (clove/pending-realize! state (f) nil)\n"
        "                   (catch Throwable e (clove/pending-realize! state nil (clove/execution-exception e))))))))\n"
        "    (CloveFuture. state)))\n"
        "(defmacro future [& body] `(future-call (fn [] ~@body)))\n"
        "(defn future? [x] (and (map? x) (= :CloveFuture (:clove/type x))))\n"
        "(defn future-done? [fut]\n"
        "  (let [s (deref (:state fut))] (boolean (or (:realized s) (:cancelled s)))))\n"
        /* cancel only wins before the fiber first runs — a running fiber is
           cooperative and cannot be interrupted */
        "(defn future-cancel [fut]\n"
        "  (let [s (deref (:state fut))]\n"
        "    (if (or (:realized s) (:started s) (:cancelled s))\n"
        "      false\n"
        "      (do (swap! (:state fut) assoc :cancelled true) true))))\n"
        "(defn future-cancelled? [fut] (boolean (:cancelled (deref (:state fut)))))\n"
        "(defn pcalls [& fns] (map deref (mapv future-call fns)))\n"
        "(defmacro pvalues [& exprs] `(pcalls ~@(map (fn [e] `(fn [] ~e)) exprs)))\n"
        "(defn realized? [x]\n"
        "  (if (and (map? x) (contains? x :clove/type))\n"
        "    (cond\n"
        "      (= :ClovePromise (:clove/type x)) (:realized (deref (:state x)))\n"
        "      (= :CloveFuture  (:clove/type x)) (:realized (deref (:state x)))\n"
        "      (= :CloveDelay   (:clove/type x)) (nil? (deref (:f x)))\n"
        "      :else true)\n"
        "    true))\n"
        /* Thread/sleep, fiber-aware (shadows the PRELUDE stub): in a fiber,
           park on the timer wheel; on the main thread, keep background fibers
           running while waiting out the deadline. */
        "(defn Thread/sleep [ms & _]\n"
        "  (if fiber/*self*\n"
        "    (fiber/sleep! ms)\n"
        "    (let [deadline (+ (clove/now-ms*) ms)]\n"
        "      (fiber/timer! deadline (fn [] nil))\n"
        "      (loop [] (when (< (clove/now-ms*) deadline) (fiber/pump!) (recur)))))\n"
        "  nil)\n");
    /* Tier 3.6: agents + STM refs (shadow the PRELUDE's degenerate shims).
     * Agents: a deftype over a state atom {:val :queue :running :error ...};
     * send enqueues, a drain FIBER runs actions serially per agent (so agents
     * need coroutines at runtime; on coro-less builds send fails like future).
     * STM: real MVCC-lite. A ref carries {:val :version}; a transaction keeps
     * in-tx values + the version of each ref at first touch, and commit
     * verifies WRITTEN and ENSURED refs are unchanged, retrying the body
     * otherwise (plain reads don't conflict — snapshot-ish, like Clojure,
     * write skew and all; that's what `ensure` is for). On a cooperative
     * scheduler a conflict requires the body to yield (sleep/deref/io) while
     * another fiber commits — rare, but the retry makes it correct.
     * Clojure fidelity kept: sends inside a transaction are held until commit
     * (a retried body re-sends nothing); commutes re-apply on the latest
     * committed value with no conflict. Divergences: no validators; sends
     * inside agent ACTIONS dispatch immediately (Clojure holds them); watches
     * are real on agents/refs but remain no-ops on atoms (swap! is a C
     * native that predates any watch registry). */
    clove_eval_string(e,
        /* The current STM transaction must be FIBER-local, not a dynamic var:
         * `binding` is a global stack, so a tx body that yields (sleep, deref,
         * io) would leak its binding to whichever context runs next — the main
         * thread's dosync would silently JOIN the parked fiber's transaction
         * (found by the retry test). The fiber *self* var is rebound around
         * every resume (item 46), so a map keyed by it (nil = main thread) is
         * correct across yields; coros hash by identity. */
        "(def clove/txs (atom {}))\n"
        "(defn clove/tx [] (get (deref clove/txs) fiber/*self*))\n"
        "(defn clove/tx-deref [r]\n"            /* first touch records the version */
        "  (let [tx (clove/tx) id (:id r)]\n"
        "    (if (contains? (deref (:vals tx)) id)\n"
        "      (get (deref (:vals tx)) id)\n"
        "      (let [s (deref (:state r))]\n"
        "        (swap! (:readv tx) assoc id (:version s))\n"
        "        (swap! (:vals tx) assoc id (:val s))\n"
        "        (:val s)))))\n"
        "(defn clove/fire-watches! [r old new]\n"
        "  (doseq [kv (:watches (deref (:state r)))] ((second kv) (first kv) r old new)))\n"
        "(defn add-watch [r k f]\n"           /* shadows the PRELUDE no-op */
        "  (cond (= :atom (type r)) (clove/atom-watches! r (assoc (or (clove/atom-watches r) {}) k f))\n"
        "        (and (map? r) (#{:CloveAgent :CloveRef} (:clove/type r)))\n"
        "        (swap! (:state r) update :watches assoc k f))\n"
        "  r)\n"
        "(defn remove-watch [r k]\n"
        "  (cond (= :atom (type r)) (clove/atom-watches! r (dissoc (clove/atom-watches r) k))\n"
        "        (and (map? r) (#{:CloveAgent :CloveRef} (:clove/type r)))\n"
        "        (swap! (:state r) update :watches dissoc k))\n"
        "  r)\n"
        /* ── agents ── */
        "(deftype CloveAgent [state]\n"
        "  clojure.lang.IDeref\n"
        "  (deref [_] (:val (deref state))))\n"
        "(defn agent [v & opts]\n"
        "  (let [o (apply hash-map opts)\n"
        "        handler (:error-handler o)\n"
        /* Clojure's default: a supplied handler implies :continue */
        "        mode (or (:error-mode o) (if handler :continue :fail))]\n"
        "    (CloveAgent. (atom {:val v :queue [] :running false :error nil\n"
        "                       :error-mode mode :error-handler handler :watches {}}))))\n"
        "(defn clove/agent-drain! [a]\n"        /* runs as a fiber; serial per agent */
        "  (let [st (:state a)]\n"
        "    (loop []\n"
        "      (if-let [action (first (:queue (deref st)))]\n"
        "        (do (swap! st update :queue subvec 1)\n"
        "            (if (try\n"
        "                  (let [old (:val (deref st))\n"
        "                        nv (apply (first action) old (second action))]\n"
        "                    (swap! st assoc :val nv)\n"
        "                    (clove/fire-watches! a old nv)\n"
        "                    true)\n"
        "                  (catch Throwable e\n"
        "                    (let [m (deref st)]\n"
        "                      (if (= :continue (:error-mode m))\n"
        "                        (do (when-let [h (:error-handler m)]\n"
        "                              (try (h a e) (catch Throwable _ nil)))\n"
        "                            true)\n"
        /* :fail — store the error, keep the remaining queue HELD */
        "                        (do (swap! st assoc :error e) false)))))\n"
        "              (recur)\n"
        "              (swap! st assoc :running false)))\n"
        "        (swap! st assoc :running false)))))\n"
        "(defn clove/agent-enqueue! [a f args]\n"
        "  (let [st (:state a)]\n"
        "    (swap! st update :queue conj [f args])\n"
        "    (when-not (or (:running (deref st)) (:error (deref st)))\n"
        "      (swap! st assoc :running true)\n"
        "      (fiber/spawn! (fn [] (clove/agent-drain! a))))\n"
        "    a))\n"
        "(defn send [a f & args]\n"
        "  (when-let [e (:error (deref (:state a)))] (throw e))\n"
        "  (if (clove/tx)\n"                    /* in-tx sends held until commit */
        "    (do (swap! (:sends (clove/tx)) conj [a f args]) a)\n"
        "    (clove/agent-enqueue! a f args)))\n"
        "(def send-off send)\n"                /* no blocking-vs-cpu pools here */
        "(defn send-via [_ a f & args] (apply send a f args))\n"
        "(defn agent-error [a] (:error (deref (:state a))))\n"
        "(defn agent-errors [a] (when-let [e (agent-error a)] (list e)))\n"
        "(defn restart-agent [a v & opts]\n"
        "  (let [st (:state a) o (apply hash-map opts)]\n"
        "    (when-not (:error (deref st))\n"
        "      (throw (ex-info \"restart-agent: agent does not need a restart\" {})))\n"
        "    (swap! st assoc :val v :error nil)\n"
        "    (when (:clear-actions o) (swap! st assoc :queue []))\n"
        "    (when (and (seq (:queue (deref st))) (not (:running (deref st))))\n"
        "      (swap! st assoc :running true)\n"
        "      (fiber/spawn! (fn [] (clove/agent-drain! a))))\n"
        "    v))\n"
        "(defn clear-agent-errors [a] (restart-agent a (:val (deref (:state a)))))\n"
        "(defn set-error-handler! [a h] (swap! (:state a) assoc :error-handler h) nil)\n"
        "(defn error-handler [a] (:error-handler (deref (:state a))))\n"
        "(defn set-error-mode! [a m] (swap! (:state a) assoc :error-mode m) nil)\n"
        "(defn error-mode [a] (:error-mode (deref (:state a))))\n"
        /* await: piggyback a marker action per agent; its promise delivers
           when everything enqueued before it has run. deref drives the pump. */
        "(defn clove/await-marker! [a]\n"
        "  (when-let [e (agent-error a)] (throw e))\n"
        "  (let [p (promise)]\n"
        "    (clove/agent-enqueue! a (fn [v] (deliver p true) v) [])\n"
        "    p))\n"
        "(defn await [& agents]\n"
        "  (doseq [p (mapv clove/await-marker! agents)] (deref p))\n"
        "  nil)\n"
        "(defn await-for [ms & agents]\n"
        "  (let [deadline (+ (clove/now-ms*) ms)]\n"
        "    (loop [ps (seq (mapv clove/await-marker! agents))]\n"
        "      (if ps\n"
        "        (if (= :clove/tmo (deref (first ps)\n"
        "                                (max 0 (- deadline (clove/now-ms*)))\n"
        "                                :clove/tmo))\n"
        "          false\n"
        "          (recur (next ps)))\n"
        "        true))))\n"
        "(defn release-pending-sends []\n"
        "  (if (clove/tx)\n"
        "    (let [sends (deref (:sends (clove/tx)))]\n"
        "      (reset! (:sends (clove/tx)) [])\n"
        "      (doseq [s sends] (clove/agent-enqueue! (nth s 0) (nth s 1) (nth s 2)))\n"
        "      (count sends))\n"
        "    0))\n"
        "(defn shutdown-agents [] nil)\n"      /* cooperative: nothing to stop */
        /* ── STM refs ── */
        "(def clove/ref-counter (atom 0))\n"
        "(deftype CloveRef [id state]\n"
        "  clojure.lang.IDeref\n"
        "  (deref [this] (if (clove/tx) (clove/tx-deref this) (:val (deref state)))))\n"
        "(defn ref [v & _] (CloveRef. (swap! clove/ref-counter inc) (atom {:val v :version 0 :watches {}})))\n"
        "(defn clove/tx-check! [op]\n"
        "  (when-not (clove/tx)\n"
        "    (throw (IllegalStateException. (str op \": no transaction running (use dosync)\")))))\n"
        "(defn ref-set [r v]\n"
        "  (clove/tx-check! \"ref-set\")\n"
        "  (let [tx (clove/tx) id (:id r)]\n"
        "    (when-not (contains? (deref (:readv tx)) id)\n"
        "      (swap! (:readv tx) assoc id (:version (deref (:state r)))))\n"
        "    (swap! (:vals tx) assoc id v)\n"
        "    (swap! (:writes tx) conj id)\n"
        "    (swap! (:refs tx) assoc id r)\n"
        "    v))\n"
        "(defn alter [r f & args] (ref-set r (apply f (do (clove/tx-check! \"alter\") (clove/tx-deref r)) args)))\n"
        "(defn commute [r f & args]\n"         /* re-applied on latest at commit; never conflicts */
        "  (clove/tx-check! \"commute\")\n"
        "  (let [tx (clove/tx) id (:id r)\n"
        "        nv (apply f (clove/tx-deref r) args)]\n"
        "    (swap! (:vals tx) assoc id nv)\n"  /* tentative, for in-tx reads */
        "    (swap! (:refs tx) assoc id r)\n"
        "    (swap! (:commutes tx) conj [id f args])\n"
        "    nv))\n"
        "(defn ensure [r]\n"                   /* read that participates in conflict detection */
        "  (clove/tx-check! \"ensure\")\n"
        "  (let [v (clove/tx-deref r)]\n"
        "    (swap! (:ensures (clove/tx)) conj (:id r))\n"
        "    (swap! (:refs (clove/tx)) assoc (:id r) r)\n"
        "    v))\n"
        "(defn clove/tx-commit! [tx]\n"
        "  (let [ids (into (deref (:writes tx)) (deref (:ensures tx)))]\n"
        "    (if (some (fn [id] (not= (get (deref (:readv tx)) id)\n"
        "                             (:version (deref (:state (get (deref (:refs tx)) id))))))\n"
        "              ids)\n"
        "      false\n"                        /* conflict: caller retries the body */
        "      (do\n"
        "        (doseq [id (deref (:writes tx))]\n"
        "          (let [r (get (deref (:refs tx)) id) st (:state r)\n"
        "                old (:val (deref st)) nv (get (deref (:vals tx)) id)]\n"
        "            (swap! st assoc :val nv :version (inc (:version (deref st))))\n"
        "            (clove/fire-watches! r old nv)))\n"
        "        (doseq [c (deref (:commutes tx))\n"
        "                :when (not (contains? (deref (:writes tx)) (nth c 0)))]\n" /* alter/ref-set already committed it (Clojure: sets.contains(ref)) */
        "          (let [r (get (deref (:refs tx)) (nth c 0)) st (:state r)\n"
        "                old (:val (deref st))\n"
        "                nv (apply (nth c 1) old (nth c 2))]\n"
        "            (swap! st assoc :val nv :version (inc (:version (deref st))))\n"
        "            (clove/fire-watches! r old nv)))\n"
        "        (doseq [s (deref (:sends tx))]\n"   /* held sends fire on success only */
        "          (clove/agent-enqueue! (nth s 0) (nth s 1) (nth s 2)))\n"
        "        true))))\n"
        "(defn clove/tx-run [f]\n"
        "  (if (clove/tx)\n"
        "    (f)\n"                            /* nested dosync joins the outer tx */
        "    (loop [attempt 0]\n"
        "      (when (> attempt 100)\n"
        "        (throw (ex-info \"dosync: transaction retry limit exceeded\" {})))\n"
        "      (let [tx {:vals (atom {}) :readv (atom {}) :writes (atom #{})\n"
        "                :ensures (atom #{}) :commutes (atom []) :refs (atom {})\n"
        "                :sends (atom [])}\n"
        "            result (do (swap! clove/txs assoc fiber/*self* tx)\n"
        "                       (try (f)\n"
        "                         (finally (swap! clove/txs dissoc fiber/*self*))))]\n"
        "        (if (clove/tx-commit! tx) result (recur (inc attempt)))))))\n"
        "(defmacro dosync [& body] `(clove/tx-run (fn [] ~@body)))\n"
        "(defmacro sync [_ & body] `(clove/tx-run (fn [] ~@body)))\n"
        "(defmacro io! [& body]\n"
        "  `(if (clove/tx)\n"
        "     (throw (IllegalStateException. \"io! block inside a transaction\"))\n"
        "     (do ~@body)))\n"
        "(defn ref-history-count [_] 0)\n"
        "(defn ref-min-history ([r] 0) ([r n] r))\n"
        "(defn ref-max-history ([r] 0) ([r n] r))\n");
    clove_eval_string(e,
        "(defn clove/slurp-maybe [p] (try (slurp p) (catch Exception e nil)))\n"
    "(defn load-file [path]\n"
    "  (let [src (or (clove/slurp-maybe path)\n"
    "                (some (fn [d] (clove/slurp-maybe (str d \"/\" path))) *load-path*)\n"
    "                (throw (ex-info (str \"load-file: not found on *load-path*: \" path) {})))]\n"
    /* incremental: a leading (ns ..) is active when later forms are read */
    "    (clove/eval-forms* src path)))\n");
    /* Top-level user code runs in the `user` namespace (like Clojure's REPL), so
     * a top-level (:refer [reduce ..]) of a core-shadowing name registers a
     * "user/reduce" refer ALIAS instead of clobbering the global core binding.
     * The preamble above loaded with cur_reader_ns NULL, so core defs stay bare
     * and core code (NULL home-ns) never sees the user refers. `user` defs are
     * kept bare too (see env_define_root) so nothing else shifts. */
    /* ── everyday gap-fill (2026-11-01 sweep vs babashka) ──
     * Missing clojure.core fns (printf, newline, read, load-string, partitionv,
     * iteration, with-precision, memfn, with-local-vars, tap>, Throwable->map,
     * amap/areduce...), and the host interop scripts reach for first: File and
     * clojure.java.io, clojure.java.shell, java.util collections, LocalDate,
     * String/Character methods, Matchers, print-table and a cl-format subset.
     * Loaded last, so these definitions win over the earlier stubs. */
    clove_eval_string(e,
        ";; ── everyday clojure.core / interop gap-fill (2026-11-01 sweep) ──\n"
        ";; printing\n"
        "(defn newline [] (print \"\\n\") nil)\n"
        "(defn printf [fmt & args] (print (apply format fmt args)) nil)\n"
        ";; parsing / numeric predicates\n"
        "(defn parse-boolean [s]\n"
        "  (when-not (string? s) (throw (IllegalArgumentException. (str \"Expected string, got \" (if (nil? s) \"nil\" (pr-str (type s)))))))\n"
        "  (case s \"true\" true \"false\" false nil))\n"
        "(defn infinite? [x] (and (double? x) (or (= x ##Inf) (= x ##-Inf))))\n"
        "(defn NaN? [x] (and (double? x) (clove/nan?* x)))\n"
        "(defn Math/floorDiv [a b] (let [q (quot a b)] (if (and (not= (rem a b) 0) (not= (neg? a) (neg? b))) (dec q) q)))\n"
        "(defn Math/floorMod [a b] (mod a b))\n"
        "(defn Math/addExact [a b] (+ a b)) (defn Math/multiplyExact [a b] (* a b))\n"
        "(defn Math/subtractExact [a b] (- a b)) (defn Math/negateExact [a] (- a))\n"
        "(defn Math/toIntExact [a] (if (and (<= a 2147483647) (>= a -2147483648)) a (throw (ArithmeticException. \"integer overflow\"))))\n"
        ";; vars\n"
        "(defn bound? [& vs] (every? var? vs))\n"
        "(defmacro with-local-vars [bindings & body]\n"
        "  `(let [~@(mapcat (fn [[n v]] [n `(atom ~v :meta {:clove/local-var true})]) (partition 2 bindings))]\n"
        "     ~@body))\n"
        "(defn var-get [v] (deref v))\n"
        "(defn var-set [v x]\n"
        "  (if (= :atom (type v)) (reset! v x) (do (alter-var-root v (constantly x)) x)))\n"
        "(defmacro memfn [name & args]\n"
        "  (let [t (gensym \"target\")]\n"
        "    `(fn [~t ~@args] (~(symbol (str \".\" name)) ~t ~@args))))\n"
        ";; tap\n"
        "(def clove/taps (atom []))\n"
        "(defn add-tap [f] (swap! clove/taps (fn [ts] (if (some #(identical? % f) ts) ts (conj ts f)))) nil)\n"
        "(defn remove-tap [f] (swap! clove/taps (fn [ts] (vec (remove #(identical? % f) ts)))) nil)\n"
        "(defn tap> [x] (doseq [f @clove/taps] (try (f x) (catch Throwable _ nil))) true)\n"
        ";; 1.12 seq fns\n"
        "(defn partitionv\n"
        "  ([n coll] (partitionv n n coll))\n"
        "  ([n step coll] (map vec (partition n step coll)))\n"
        "  ([n step pad coll] (map vec (partition n step pad coll))))\n"
        "(defn partitionv-all\n"
        "  ([n coll] (partitionv-all n n coll))\n"
        "  ([n step coll] (map vec (partition-all n step coll))))\n"
        "(defn splitv-at [n coll] [(vec (take n coll)) (drop n coll)])\n"
        "(defn iteration [step & {:keys [somef vf kf initk] :or {vf identity kf identity somef some?}}]\n"
        "  ((fn next-step [k]\n"
        "     (lazy-seq\n"
        "       (let [ret (step k)]\n"
        "         (when (somef ret)\n"
        "           (cons (vf ret)\n"
        "                 (when-some [nk (kf ret)] (next-step nk)))))))\n"
        "   initk))\n"
        ";; arrays\n"
        "(defmacro amap [a idx ret expr]\n"
        "  `(let [a# ~a ~ret (aclone a#)]\n"
        "     (loop [~idx 0]\n"
        "       (if (< ~idx (alength a#))\n"
        "         (do (aset ~ret ~idx ~expr) (recur (unchecked-inc ~idx)))\n"
        "         ~ret))))\n"
        "(defmacro areduce [a idx ret init expr]\n"
        "  `(let [a# ~a]\n"
        "     (loop [~idx 0 ~ret ~init]\n"
        "       (if (< ~idx (alength a#)) (recur (unchecked-inc ~idx) ~expr) ~ret))))\n"
        "(defn clove/prim-array [t n-or-coll]\n"
        "  (let [n? (number? n-or-coll)]\n"
        "    (case t\n"
        "      (:int :bigint) (if n? (long-array n-or-coll) (long-array (vec n-or-coll)))\n"
        "      :double (if n? (double-array n-or-coll) (double-array (vec n-or-coll)))\n"
        "      :char (object-array (if n? (repeat n-or-coll (char 0)) (map char n-or-coll)))\n"
        "      (:bool :boolean) (object-array (if n? (repeat n-or-coll false) (map boolean n-or-coll)))\n"
        "      (object-array (if n? n-or-coll (vec n-or-coll))))))\n"
        "(defn make-array [t & dims]\n"
        "  (if (next dims)\n"
        "    (object-array (vec (repeatedly (first dims) #(apply make-array t (rest dims)))))\n"
        "    (clove/prim-array t (first dims))))\n"
        "(defn to-array [coll] (object-array (vec coll)))\n"
        "(defn into-array\n"
        "  ([coll] (object-array (vec coll)))\n"
        "  ([t coll] (clove/prim-array t coll)))\n"
        "(defn char-array ([n-or-coll] (clove/prim-array :char (if (string? n-or-coll) (seq n-or-coll) n-or-coll)))\n"
        "  ([n init] (object-array (if (number? init) (repeat n (char 0)) (take n (concat (map char init) (repeat (char 0))))))))\n"
        "(defn boolean-array ([n-or-coll] (clove/prim-array :bool n-or-coll)))\n"
        "(defn aclone [a] (if (= :transient-vector (type a)) (object-array (vec a)) (let [v (vec a)] (if (every? double? v) (double-array v) (long-array v)))))\n"
        ";; exceptions\n"
        "(defn clove/ex-class-sym [e]\n"
        "  (let [c (or (clove/ex-class* e) :Throwable)\n"
        "        pre (case c\n"
        "              (:ExceptionInfo :ArityException) \"clojure.lang.\"\n"
        "              (:IOException :FileNotFoundException :EOFException :UncheckedIOException) \"java.io.\"\n"
        "              \"java.lang.\")]\n"
        "    (symbol (str pre (name c)))))\n"
        "(defn Throwable->map [e]\n"
        "  (let [chain (take-while some? (iterate ex-cause e))\n"
        "        root (last chain)\n"
        "        via (mapv (fn [x] (cond-> {:type (clove/ex-class-sym x) :message (ex-message x) :at '[clove.core invoke \"NO_SOURCE_FILE\" 0]}\n"
        "                            (ex-data x) (assoc :data (ex-data x))))\n"
        "                  chain)]\n"
        "    (cond-> {:via via :trace [] :cause (ex-message root)}\n"
        "      (ex-data root) (assoc :data (ex-data root)))))\n"
        "(defn .printStackTrace [e & _]\n"
        "  (binding [*out* *err*]\n"
        "    (println (str e))\n"
        "    (println \"\\tat clove (NO_SOURCE_FILE)\")\n"
        "    (loop [c (ex-cause e)]\n"
        "      (when c (println (str \"Caused by: \" c)) (recur (ex-cause c)))))\n"
        "  nil)\n"
        "(defn clove/ex-ctor [cls]\n"
        "  (fn ([] (clove/ex-typed* cls (ex-info nil {})))\n"
        "      ([msg] (if (and (map? msg) (clove/ex-class* msg))\n"
        "               (clove/ex-typed* cls (ex-info (str msg) {} msg))\n"
        "               (clove/ex-typed* cls (ex-info (when (some? msg) (str msg)) {}))))\n"
        "      ([msg c] (clove/ex-typed* cls (ex-info (when (some? msg) (str msg)) {} c)))))\n"
        "(doseq [c [:Throwable :Exception :Error :AssertionError :RuntimeException :IllegalArgumentException\n"
        "           :IllegalStateException :UnsupportedOperationException :ArithmeticException\n"
        "           :NumberFormatException :IndexOutOfBoundsException :NullPointerException\n"
        "           :ClassCastException :InterruptedException]]\n"
        "  (eval (list 'def (symbol (str (name c) \".\")) (list 'clove/ex-ctor c))))\n"
        ";; BigDecimal precision\n"
        "(defmacro with-precision [precision & exprs]\n"
        "  (let [[body rm] (if (= (first exprs) :rounding) [(nnext exprs) (second exprs)] [exprs nil])]\n"
        "    (when (and rm (not= (name rm) \"HALF_UP\"))\n"
        "      (throw (IllegalArgumentException. (str \"with-precision: only HALF_UP rounding is supported, got \" rm))))\n"
        "    `(binding [*math-context* {:clove/type :MathContext :precision ~precision :rounding :HALF_UP}] ~@body)))\n"
        ";; regex matchers: re-matcher / re-find / re-groups\n"
        "(defn re-matcher [pat s] (atom {:clove/matcher true :pat pat :s (clove/cs->str s) :pos 0 :groups nil}))\n"
        "(defn clove/matcher? [m] (and (= :atom (type m)) (:clove/matcher (deref m))))\n"
        "(let [native-re-find re-find]\n"
        "  (defn re-find\n"
        "    ([m] (if (clove/matcher? m)\n"
        "           (let [{:keys [pat s pos]} (deref m)]\n"
        "             (if-let [[start end g] (when (<= pos (count s)) (clove/re-find-at pat s pos))]\n"
        "               (do (swap! m assoc :pos (if (= start end) (inc end) end) :groups g :start start :end end)\n"
        "                   (if (= 1 (count g)) (first g) g))\n"
        "               (do (swap! m assoc :groups nil) nil)))\n"
        "           (throw (IllegalArgumentException. \"re-find: expected a Matcher\"))))\n"
        "    ([re s] (native-re-find re s))))\n"
        "(defn re-groups [m]\n"
        "  (let [g (:groups (deref m))]\n"
        "    (when-not g (throw (IllegalStateException. \"No match found\")))\n"
        "    (if (= 1 (count g)) (first g) g)))\n"
        "(defn .find [m] (boolean (re-find m)))\n"
        "(defn .start [m & _] (:start (deref m)))\n"
        "(defn .end [m & _] (:end (deref m)))\n"
        ";; slurp of a Reader / StringReader / BufferedReader, *in*, and a File\n"
        "(let [native-slurp slurp]\n"
        "  (defn slurp [f & opts]\n"
        "    (cond (and (map? f) (#{:java.io.Reader :java.io.PushbackReader} (:clove/type f)))\n"
        "          (let [a (:rdr f) {:keys [s pos pb]} @a]\n"
        "            (reset! a {:s s :pos (count s) :pb nil})\n"
        "            (str (when pb (char pb)) (subs s (min pos (count s)))))\n"
        "          (and (map? f) (#{:LineReader :StringBuilder} (:clove/type f))) (clove/reader-content* f)\n"
        "          (clove/stdin? f) (let [p @clove/stdin-rest] (reset! clove/stdin-rest nil) (str p (clove/stdin-slurp*)))\n"
        "          :else (native-slurp (str f)))))\n"
        ";; *in*: with-in-str binds it to a StringReader; read-line / read / slurp read from it\n"
        "(defmacro with-in-str [s & body] `(binding [*in* (StringReader. ~s)] ~@body))\n"
        "(defn clove/rdr-rest [r]\n"
        "  (let [a (:rdr r) {:keys [s pos pb]} @a] (str (when pb (char pb)) (subs s (min pos (count s))))))\n"
        "(defn clove/rdr-consume! [r rest-str] (reset! (:rdr r) {:s rest-str :pos 0 :pb nil}))\n"
        "(defn clove/rdr? [r] (and (map? r) (#{:java.io.Reader :java.io.PushbackReader} (:clove/type r))))\n"
        "(let [native-read-line read-line]\n"
        "  (def clove/stdin-rest (atom nil))   ; stdin read so far but not yet consumed (a pushback buffer)\n"
        "  (def clove/stdin-line* native-read-line)\n"
        "  (defn read-line []\n"
        "    (cond (clove/rdr? *in*)\n"
        "          (let [s (clove/rdr-rest *in*)]\n"
        "            (when (seq s)\n"
        "              (let [i (str/index-of s \"\\n\")\n"
        "                    line (if i (subs s 0 i) s)]\n"
        "                (clove/rdr-consume! *in* (if i (subs s (inc i)) \"\"))\n"
        "                (if (str/ends-with? line \"\\r\") (subs line 0 (dec (count line))) line))))\n"
        "          (and (map? *in*) (= :LineReader (:clove/type *in*))) (.readLine *in*)\n"
        "          :else (clove/stdin-read-line))))\n"
        "(defn clove/stdin-read-line []\n"
        "  (if-some [p @clove/stdin-rest]\n"
        "    ;; text a stdin `read` pulled in but did not consume comes first\n"
        "    (let [i (str/index-of p \"\\n\")]\n"
        "      (reset! clove/stdin-rest (when (and i (< (inc i) (count p))) (subs p (inc i))))\n"
        "      (if i (subs p 0 i) (str p (or (clove/stdin-line*) \"\"))))\n"
        "    (clove/stdin-line*)))\n"
        ";; *in* and System/in are stdin; readers over them stream it a line at a time\n"
        "(defn clove/stdin? [x] (and (map? x) (= :clove/Stdin (:clove/type x))))\n"
        "(def ^:dynamic *in* {:clove/type :clove/Stdin})\n"
        "(def System/in {:clove/type :clove/Stdin})\n"
        "(defn clove/stdin-lines [] (lazy-seq (when-some [l (clove/stdin-read-line)] (cons l (clove/stdin-lines)))))\n"
        "(let [prev java.io.BufferedReader.]\n"
        "  (defn java.io.BufferedReader. [x & _]\n"
        "    (if (clove/stdin? x) {:clove/type :LineReader :lines (atom (clove/stdin-lines))} (prev x))))\n"
        "(def BufferedReader. java.io.BufferedReader.)\n"
        "(defn java.io.InputStreamReader. [x & _] x)\n"
        "(def InputStreamReader. java.io.InputStreamReader.)\n"
        "(defn clove/read-from [r eof-error? eof-value]\n"
        "  (cond (clove/rdr? r)\n"
        "        (if-let [[form rst] (clove/read-one* (clove/rdr-rest r))]\n"
        "          (do (clove/rdr-consume! r rst) form)\n"
        "          (if eof-error? (throw (clove/ex-typed* :RuntimeException (ex-info \"EOF while reading\" {}))) eof-value))\n"
        "        (string? r) (clove/read-from (StringReader. r) eof-error? eof-value)\n"
        "        :else   ; real stdin: accumulate lines until one whole form reads; keep the rest\n"
        "        (loop [buf (or @clove/stdin-rest \"\")]\n"
        "          (reset! clove/stdin-rest nil)\n"
        "          (let [r1 (try (clove/read-one* buf) (catch Exception e ::incomplete))]\n"
        "            (if (vector? r1)\n"
        "              (let [[form rst] r1]\n"
        "                (when (seq rst) (reset! clove/stdin-rest rst))\n"
        "                form)\n"
        "              (if-some [l (clove/stdin-line*)]\n"
        "                (recur (str buf l \"\\n\"))\n"
        "                (if (or eof-error? (= r1 ::incomplete))\n"
        "                  (throw (clove/ex-typed* :RuntimeException (ex-info \"EOF while reading\" {})))\n"
        "                  eof-value)))))))\n"
        "(defn read\n"
        "  ([] (clove/read-from *in* true nil))\n"
        "  ([stream] (clove/read-from stream true nil))\n"
        "  ([stream eof-error? eof-value] (clove/read-from stream eof-error? eof-value))\n"
        "  ([opts stream] (clove/read-from stream (not (contains? opts :eof)) (:eof opts))))\n"
        "(defn read+string\n"
        "  ([] (read+string *in*))\n"
        "  ([stream & _]\n"
        "   (let [before (if (clove/rdr? stream) (clove/rdr-rest stream) \"\")\n"
        "         form (read stream)\n"
        "         after (if (clove/rdr? stream) (clove/rdr-rest stream) \"\")]\n"
        "     [form (str/trim (subs before 0 (- (count before) (count after))))])))\n"
        "(defn load-string [s] (clove/eval-forms* s \"NO_SOURCE_FILE\"))\n"
        "(defn load-reader [r] (load-string (slurp r)))\n"
        "(defn clojure.lang.LispReader$StringReader. [] (fn [& _] (read-string (str \"\\\"\" (if (clove/rdr? *in*) (clove/rdr-rest *in*) *in*)))))\n"
        "(defn seque ([coll] (lazy-seq (seq coll))) ([_ coll] (lazy-seq (seq coll))))\n"
        ";; macroexpand-1 of the forms clove implements natively (JVM-shaped expansions)\n"
        "(defn clove/expand-native [form]\n"
        "  (let [[op & args] form\n"
        "        nm (when (symbol? op) (if (= \"clojure.core\" (namespace op)) (name op) (when-not (namespace op) (name op))))]\n"
        "    (case nm\n"
        "      \"when\" (list 'if (first args) (cons 'do (rest args)))\n"
        "      \"cond\" (when (seq args)\n"
        "               (list 'if (first args)\n"
        "                     (if (next args) (second args) (throw (IllegalArgumentException. \"cond requires an even number of forms\")))\n"
        "                     (cons 'clojure.core/cond (nnext args))))\n"
        "      \"and\" (cond (empty? args) true\n"
        "                  (empty? (rest args)) (first args)\n"
        "                  :else (let [g (gensym \"and__\")]\n"
        "                          (list 'let* [g (first args)] (list 'if g (cons 'clojure.core/and (rest args)) g))))\n"
        "      \"or\" (cond (empty? args) nil\n"
        "                 (empty? (rest args)) (first args)\n"
        "                 :else (let [g (gensym \"or__\")]\n"
        "                         (list 'let* [g (first args)] (list 'if g g (cons 'clojure.core/or (rest args))))))\n"
        "      \"let\" (list* 'let* args)\n"
        "      \"loop\" (list* 'loop* args)\n"
        "      \"fn\" (let [[nm' sigs] (if (symbol? (first args)) [(first args) (rest args)] [nil args])\n"
        "                 sigs (if (vector? (first sigs)) (list sigs) sigs)]\n"
        "             (if nm' (list* 'fn* nm' sigs) (cons 'fn* sigs)))\n"
        "      \"defn\" (let [[n & more] args\n"
        "                   [doc more] (if (string? (first more)) [(first more) (rest more)] [nil more])\n"
        "                   more (if (map? (first more)) (rest more) more)\n"
        "                   sigs (if (vector? (first more)) (list more) more)]\n"
        "               (if doc (list 'def n doc (cons 'clojure.core/fn sigs)) (list 'def n (cons 'clojure.core/fn sigs))))\n"
        "      form)))\n"
        "(let [native-mx1 macroexpand-1]\n"
        "  (defn macroexpand-1 [form]\n"
        "    (let [r (if (and (seq? form) (contains? '#{let* loop* fn*} (first form))) form (native-mx1 form))]\n"
        "      (if (and (identical? r form) (seq? form))\n"
        "        (clove/expand-native form)\n"
        "        r))))\n"
        ";; time prints its report with prn (a quoted string), as clojure.core/time does\n"
        "(defmacro time [expr]\n"
        "  `(let [t0# (clove/now-ms*) v# ~expr]\n"
        "     (prn (str \"Elapsed time: \" (- (clove/now-ms*) t0#) \" msecs\"))\n"
        "     v#))\n");
#ifdef CLOVE_OS
    clove_os_init(e);
#endif
#ifdef CLOVE_COMPAT
    clove_compat_init(e);
#endif
    register_ns(intern("clojure.core", 12));   /* core is native; make it findable */
    if (env_root(e) == ridx_env) core_seal();
    set_cur_ns(env_root(e), intern("user", 4));
    return e;
}

/* Set true when the most recent clove_eval_string raised (vs returned nil).
 * The nREPL uses it to send eval-error instead of a bogus value=nil. */
bool clove_eval_errored;

Clove *clove_eval_string(CloveEnv *env, const char *src) {
    char stack_anchor;
    clove_set_stack_base(&stack_anchor);  /* ensure at least this frame is scanned */
    Clove * volatile result = NIL;  /* survives the error longjmp */
    clove_eval_errored = false;
    if (setjmp(err_jmp) != 0) { print_error(); vsp = 0; eval_sp = 0; vm_tsp = 0; clove_eval_errored = true; return NIL; }
    while (*src) {
        skip_ws(&src);
        if (!*src) break;
        Clove *form = read_form(&src);
        if (!form) break;
        result = eval(env, form);
    }
    return result;
}

void clove_print(Clove *v) { print(v); }

#ifdef __EMSCRIPTEN__
/* ── WebAssembly exports (standalone notebooks: clove notebook -S) ──
 * One interpreter per page. The page calls clove_wasm_eval through
 * ccall(..., {async: true}): a GC suspends to the event loop mid-eval
 * (emscripten_scan_registers), so callers must await each call and never
 * start another while one is pending. Returns a string result verbatim and
 * anything else pr-str'd; NULL on an error (see clove_wasm_last_error).
 * Returned strings are owned here and valid until the next call. */
static CloveEnv *clove_wasm_env;
static char *clove_wasm_out, *clove_wasm_err;

EMSCRIPTEN_KEEPALIVE const char *clove_wasm_last_error(void) { return clove_wasm_err; }

EMSCRIPTEN_KEEPALIVE const char *clove_wasm_eval(const char *src) {
    char anchor;
    clove_set_stack_base(&anchor);
    if (!clove_wasm_env) clove_wasm_env = clove_new_env();
    Clove *v = clove_eval_string(clove_wasm_env, src);
    if (clove_eval_errored) {
        SBuf sb = {0}; sb_grow(&sb, 1); sb.data[0] = '\0';
        if (cur_exc && cur_exc != NIL) print_to(&sb, cur_exc, true);
        else for (const char *p = err_msg; *p; p++) sb_putc(&sb, *p);
        free(clove_wasm_err); clove_wasm_err = sb.data;
        return NULL;
    }
    SBuf sb = {0}; sb_grow(&sb, 1); sb.data[0] = '\0';
    if (v->tag == CLOVE_STRING) { for (const char *p = v->as.str; *p; p++) sb_putc(&sb, *p); }
    else print_to(&sb, v, true);
    free(clove_wasm_out); clove_wasm_out = sb.data;
    return clove_wasm_out;
}
#endif

#ifndef CLOVE_NO_MAIN
#include "cli.h"   /* the clove command; embedders define CLOVE_NO_MAIN */
#endif
