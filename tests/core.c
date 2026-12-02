/* The embedded core, built without os.h and compat.h (make test-core): everyday
 * Clojure must work, and what those files add must be absent. */
#define CLOVE_NO_MAIN
#include "../clove.c"

static int failed;
static void check(CloveEnv *env, const char *src, const char *want) {
    Clove *v = clove_eval_string(env, src);
    SBuf sb = {0};
    if (clove_eval_errored) sb_puts(&sb, "<error>");
    else print_to(&sb, v, true);
    if (strcmp(sb.data, want)) { printf("FAIL: %s\n  expected %s got %s\n", src, want, sb.data); failed++; }
    free(sb.data);
}

int main(int argc, char **argv) {
    (void)argv;
    clove_set_stack_base(&argc);
    /* a prelude form that needs a missing name prints an error and drops the
       rest of its chunk, so any output here is a failure */
    clove_err = tmpfile();
    CloveEnv *env = clove_new_env();
    long noise = ftell(clove_err);
    clove_err = NULL;
    if (noise != 0) { printf("FAIL: loading the prelude printed errors\n"); failed++; }
    check(env, "(into {} (map (juxt identity inc)) [1 2])", "{1 2, 2 3}");
    check(env, "(defmulti f :k) (defmethod f 1 [_] :one) (f {:k 1})", ":one");
    check(env, "(defprotocol P (m [x])) (defrecord R [a] P (m [_] a)) (m (->R 7))", "7");
    check(env, "(try (/ 1 0) (catch ArithmeticException e (ex-message e)))", "\"Divide by zero\"");
    check(env, "(try (throw (IllegalStateException. \"x\")) (catch Exception e (ex-message e)))", "\"x\"");
    check(env, "(with-precision 3 (/ 1M 3M))", "0.333M");
    check(env, "(let [m (re-matcher #\"\\d\" \"a1b2\")] [(re-find m) (re-find m)])", "[\"1\" \"2\"]");
    check(env, "(with-in-str \"hi\\n[1 2]\" [(read-line) (read)])", "[\"hi\" [1 2]]");
    check(env, "(with-out-str (printf \"%05.2f|%s\" 3.14159 [1]))", "\"03.14|[1]\"");
    check(env, "(dosync (alter (ref 1) inc))", "2");
    check(env, "(pr-str #inst \"2020-01-01\" (macroexpand-1 '(when a b)))", "\"#inst \\\"2020-01-01T00:00:00.000-00:00\\\" (if a (do b))\"");
    check(env, "(resolve 'java.time.LocalDate/of)", "nil");
    check(env, "(resolve 'java.util.ArrayList.)", "nil");
    check(env, "@(future (+ 1 2))", "3");
    check(env, "(deref (promise) 5 :late)", ":late");
    for (const char **n = (const char *[]){ "sh", "clove/sh-lines*", "clove/proc*", "clojure.java.shell/sh",
            "tcp/listen", "tcp/connect", "ffi-load*", "ffi/define*", "clove/md5*", NULL }; *n; n++) {
        char src[64];
        snprintf(src, sizeof src, "(resolve '%s)", *n);
        check(env, src, "nil");
    }
    if (failed) return 1;
    printf("core: all checks pass\n");
    return 0;
}
