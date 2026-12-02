; clove regression tests — each (assert= expected actual) prints PASS/FAIL.
; Run: ./clove tests.clj   (or: make test)
;
; The verdict is the EXIT STATUS plus the last line ("tests complete: N passed,
; M failed"), not a grep of the output: tests are free to print words like
; "error". A script-mode abort exits non-zero before the summary is reached.

(def clove-test-passed (atom 0))
(def clove-test-failed (atom 0))
;; assert= is a macro so a failure names the expression that failed
;; (and, where the reader recorded it, its line): with ~2300 assertions a bare
;; "expected true got false" from a CI log was hard to place.
(defn assert=* [expected actual form line]
  (if (= expected actual)
    (do (swap! clove-test-passed inc) (println "PASS"))
    (do (swap! clove-test-failed inc)
        (println "FAIL: expected" (pr-str expected) "got" (pr-str actual))
        (println "  in" (str (when line (str "line " line ": "))) (pr-str form)))))
(defmacro assert= [expected actual]
  `(assert=* ~expected ~actual '~actual ~(:line (meta &form))))

; Platform capability probes — sections that need a POSIX shell + cc (FFI,
; JIT, subprocess e2e) or coroutines (csp, futures, core.async) self-skip
; where those are absent (Windows; coro-less builds). Skipped sections print
; a SKIP marker so a sweep can tell "passed" from "not attempted".
(def clove-test-unix? (not= :windows (clove/os*)))
(def clove-test-coro? (try (coro/alive? (coro/new (fn [] nil)))
                          (catch Exception e false)))
(when-not clove-test-unix? (println "SKIP: unix-only sections (FFI/JIT/shell)"))
(when-not clove-test-coro? (println "SKIP: coroutine sections (coro/csp/futures/core.async)"))

; arithmetic & numbers
(assert= 6 (+ 1 2 3))
(assert= 2432902008176640000 (reduce * (range 1 21)))
(assert= 2 (mod -7 3))
;; abs of Long/MIN_VALUE is itself (Math.abs), not a "long overflow". Up here
;; because the FFI section below rebinds `abs` to libc's.
(assert= [-9223372036854775808 3 2.5 7/2] [(abs -9223372036854775808) (abs -3) (abs -2.5) (abs -7/2)])
(assert= -1 (rem -7 3))
; a fused multiply-add left a residue here, and mod turned it into 1.1666666666666667
(assert= "[0.0 0.0 0.0]" (pr-str [(rem 2.0 1/3) (rem 1.5 (rem 0.1 7)) (mod -7/2 (+ 1/6 1.0))]))
(assert= 3.5 (/ 7.0 2))
(assert= true (< 1 2 3))
(assert= false (< 1 3 2))
(assert= true (>= 3 3 2))

; control flow
(assert= :yes (if (< 1 2) :yes :no))
(assert= :c (cond (< 3 1) :a (< 3 2) :b :else :c))
(assert= nil (and 1 2 nil 3))
(assert= 7 (or nil false 7))
(assert= nil (when false :never))
(assert= :ok (when true :ok))

; loop/recur — stack safe
(assert= 45 (loop [i 0 acc 0] (if (< i 10) (recur (inc i) (+ acc i)) acc)))
(assert= 1000000 (loop [i 0] (if (< i 1000000) (recur (inc i)) i)))

; fn-level recur
(defn countdown [n] (if (zero? n) :liftoff (recur (dec n))))
(assert= :liftoff (countdown 100000))

; variadics & apply
(defn my-sum [& xs] (reduce + 0 xs))
(assert= 10 (my-sum 1 2 3 4))
(assert= 10 (apply my-sum [1 2 3 4]))
(assert= 10 (apply my-sum 1 2 [3 4]))

; collections
(assert= [1 2 3 4] (conj [1 2] 3 4))
(assert= (list 0 1 2) (conj (list 1 2) 0))
(assert= 20 (nth [10 20 30] 1))
(assert= :dflt (nth [10] 5 :dflt))
(assert= true (= [1 2 3] (list 1 2 3)))
(assert= 2 (second [1 2 3]))
(assert= 3 (last [1 2 3]))
(assert= (list 3 2 1) (reverse [1 2 3]))

; maps
(def person {:name "Rich" :age 17})
(assert= "Rich" (:name person))
(assert= 18 (:age (assoc person :age 18)))
(assert= 17 (:age person))                       ; persistence!
(assert= {:name "Rich"} (dissoc person :age))
(assert= true (contains? person :name))
(assert= {:a 1 :b 3 :c 4} (merge {:a 1 :b 2} {:b 3 :c 4}))
(assert= true (= {:a 1 :b 2} {:b 2 :a 1}))
(assert= :v ({:k :v} :k))
(assert= :fallback (:missing person :fallback))
(assert= 42 (get {:x 42} :x))
(assert= [10 20] (assoc [10 99] 1 20))

; seq library
(assert= (list 1 4 9) (map (fn [x] (* x x)) [1 2 3]))
(assert= (list 0 2 4) (filter (fn [x] (zero? (mod x 2))) (range 6)))
(assert= 15 (reduce + (range 6)))
(assert= (list 0 1 2) (take 3 (range 100)))
(assert= (list 8 9) (drop 8 (range 10)))
(assert= (list 0 2 4 6 8) (range 0 10 2))
(assert= nil (seq []))

; strings
(assert= "n=42" (str "n=" 42))
(assert= "" (str nil))
(assert= 5 (count "hello"))
(assert= "[1 2]" (pr-str [1 2]))

; higher order
(defn comp2 [f g] (fn [x] (f (g x))))
(assert= 10 ((comp2 inc (fn [x] (* x 3))) 3))
(assert= (list 2 3 4) (map inc [1 2 3]))

; unary arithmetic
(assert= -5 (- 5))
(assert= 1/2 (/ 2))       ; exact rationals now, like Clojure
(assert= 7/2 (/ 7 2))
(assert= 0.5 (/ 2.0))     ; float division stays float
(assert= 3.5 (/ 7.0 2))
(assert= 3 (/ 6 2))

; macros: quasiquote
(assert= (list 1 2 3) `(1 2 ~(+ 1 2)))
(assert= (list 1 2 3 4) `(1 ~@(list 2 3) 4))
(assert= [1 2 3] `[1 ~(inc 1) 3])

; defmacro
(defmacro unless [test & body] `(if ~test nil (do ~@body)))
(assert= :ran (unless false :ran))
(assert= nil (unless true :never))
(defmacro twice [form] `(do ~form ~form))
(def counter-val 0)
(twice (def counter-val (inc counter-val)))
(assert= 2 counter-val)

; prelude fns
(assert= true (even? 4))
(assert= true (odd? 7))
(assert= 5 (abs -5))
(assert= 9 (max 3 9 1))
(assert= 1 (min 3 9 1))
(assert= true (not= 1 2))
(assert= 7 ((comp inc (partial * 2)) 3))
(assert= [1 2 3] (into [] (list 1 2 3)))
(assert= [2 4 6] (mapv (partial * 2) [1 2 3]))
(assert= [0 2 4] (filterv even? (range 6)))
(assert= (list :x :x :x) (repeat 3 :x))
(assert= (list 1 2 3 4) (concat [1 2] (list 3 4)))

; threading macros
(assert= 7 (-> 3 inc (* 2) dec))
(assert= (list 2 4) (->> (range 5) (map inc) (filter even?)))
(assert= :ok (when-not false :ok))
(assert= :b (if-not true :a :b))

; ── regression tests from the bug-hunt pass ──

; string escapes round-trip
(assert= 3 (count "a\nb"))
(assert= "a\nb" (str "a" "\n" "b"))
(assert= "\"a\\nb\"" (pr-str "a\nb"))
(assert= "tab\there" (str "tab\there"))

; ~@ splices vectors and maps, not just lists
(assert= (list 1 2 3 4) `(1 ~@[2 3] 4))
(assert= (list 0 [:a 1]) `(0 ~@{:a 1}))

; unquote inside map literals in templates
(assert= {:k 3} `{:k ~(+ 1 2)})

; cons keeps lists proper across collection types
(assert= (list 1 2 3) (cons 1 [2 3]))
(assert= (list 1) (cons 1 nil))

; doubles print distinctly from ints
(assert= "1.0" (str 1.0))
(assert= "1" (str 1))
(assert= "1/2" (str (/ 2)))
(assert= "0.5" (str (/ 2.0)))

; conj onto nil
(assert= (list 2 1) (conj nil 1 2))

; ── GC ──

; survivors: data reachable from the root env must live through collections
(def gc-keep [1 2.5 {:a "alpha" :b (list :x :y)} "string" (fn [x] (* x x))])
(gc)
(assert= 1 (first gc-keep))
(assert= {:a "alpha" :b (list :x :y)} (nth gc-keep 2))
(assert= 49 ((nth gc-keep 4) 7))

; churn: generate garbage across collections, then verify survivors again
(loop [i 0]
  (when (< i 50000)
    (str "garbage" i [i {:k i}])
    (recur (inc i))))
(gc)
(gc)
(assert= "alpha" (:a (nth gc-keep 2)))
(assert= 49 ((nth gc-keep 4) 7))

; closures keep their captured environments alive
(def make-adder (fn [n] (fn [x] (+ x n))))
(def add10 (make-adder 10))
(gc)
(assert= 17 (add10 7))

; ── try/catch/finally + throw ──

(assert= :caught (try (throw (ex-info "boom" {})) (catch Exception e :caught)))
(assert= :ok (try :ok (catch Exception e :never)))
(assert= "boom" (ex-message (try (throw (ex-info "boom" {})) (catch Exception e e))))
(assert= 7 (:code (ex-data (try (throw (ex-info "boom" {:code 7})) (catch Exception e e)))))

; interpreter errors are catchable too; their value is the message string
(assert= true (string? (try (/ 1 0) (catch Exception e e))))
(assert= :div (try (/ 1 0) (catch Exception e :div)))
(assert= :unresolved (try no-such-symbol (catch Exception e :unresolved)))

; throw any value
(assert= 42 (try (throw 42) (catch Exception e e)))

; nested: inner try without catch rethrows outward
(assert= :outer (try (try (throw (ex-info "x" {}))) (catch Exception e :outer)))

; errors in the handler propagate
(assert= :outer2 (try
                   (try (throw 1) (catch Exception e (throw 2)))
                   (catch Exception e :outer2)))

; ── atoms ──

(def counter (atom 0))
(assert= 0 @counter)
(assert= 5 (reset! counter 5))
(assert= 6 (swap! counter inc))
(assert= 16 (swap! counter + 10))
(assert= 16 @counter)
(assert= 5 @(atom 5))

; atoms keep their contents alive across GC
(def boxed (atom [1 2 {:k "v"}]))
(gc)
(assert= [1 2 {:k "v"}] @boxed)

; finally runs on normal exit, on body throw, and on handler throw
(def fin-log (atom []))
(try :ok (finally (swap! fin-log conj :normal)))
(try (throw 1) (catch Exception e e) (finally (swap! fin-log conj :caught)))
(try (try (throw 1) (finally (swap! fin-log conj :uncaught))) (catch Exception e e))
(try
  (try (throw 1) (catch Exception e (throw 2)) (finally (swap! fin-log conj :handler-threw)))
  (catch Exception e e))
(assert= [:normal :caught :uncaught :handler-threw] @fin-log)

; exception value survives a GC between throw and catch
(assert= {:message "gced" :data {:n 1}}
         (try (throw (ex-info "gced" {:n 1}))
              (catch Exception e (do (gc) e))))

; ── multi-arity fn ──

(defn greet
  ([] (greet "world"))
  ([who] (str "hello " who))
  ([who & more] (str "hello " who " and " (count more) " others")))
(assert= "hello world" (greet))
(assert= "hello rich" (greet "rich"))
(assert= "hello a and 2 others" (greet "a" "b" "c"))

; recur works inside an arity
(defn sum-to
  ([n] (sum-to n 0))
  ([n acc] (if (zero? n) acc (recur (dec n) (+ acc n)))))
(assert= 55 (sum-to 10))

; ── destructuring ──

; sequential
(assert= 3 (let [[a b] [1 2]] (+ a b)))
(assert= 1 (let [[a] [1 2 3]] a))
(assert= nil (let [[a b c] [1 2]] c))               ; nil-fills past the end
(assert= (list 2 3) (let [[_ & r] [1 2 3]] r))
(assert= [1 2 3] (let [[a :as whole] [1 2 3]] whole))
(assert= 6 (let [[[a b] c] [[1 2] 3]] (+ a b c)))   ; nested
(assert= 3 (let [[a b] (list 1 2)] (+ a b)))        ; lists destructure too

; map
(assert= 1 (let [{a :x} {:x 1}] a))
(assert= 3 (let [{:keys [x y]} {:x 1 :y 2}] (+ x y)))
(assert= 42 (let [{:keys [missing] :or {missing 42}} {}] missing))
(assert= {:x 1} (let [{:keys [x] :as m} {:x 1}] m))
(assert= 7 (let [{{:keys [inner]} :outer} {:outer {:inner 7}}] inner))

; in fn params
(defn dist2 [[x1 y1] [x2 y2]] (+ (* (- x2 x1) (- x2 x1)) (* (- y2 y1) (- y2 y1))))
(assert= 25 (dist2 [0 0] [3 4]))
(defn full-name [{:keys [first last]}] (str first " " last))
(assert= "Rich Hickey" (full-name {:first "Rich" :last "Hickey"}))

; destructured & rest
(defn first-two [& [a b]] [a b])
(assert= [1 2] (first-two 1 2 3 4))

; ── sort / compare ──
(assert= (list 1 2 3) (sort [3 1 2]))
(assert= (list 3 2 1) (sort (fn [a b] (> a b)) [1 3 2]))
(assert= (list "a" "aa" "aaa") (sort-by count ["aaa" "a" "aa"]))
(assert= -1 (compare 1 2))
(assert= 0 (compare [1 2] [1 2]))
(assert= 1 (compare [1 2 3] [1 2]))
(assert= -1 (compare [2] [1 10]))                          ; vectors: count first, then elements
(assert= (quote ([2] [1 2] [1 10])) (sort compare [[2] [1 10] [1 2]]))
(assert= -1 (compare nil 1))          ; nil sorts first
(assert= :incomparable (try (compare 1 "x") (catch Exception e :incomparable)))

; ── seq utilities ──
(assert= (list 1 1 2 2) (mapcat (fn [x] (list x x)) [1 2]))
(assert= (list 1 3) (remove even? (range 5)))
(assert= (list 0 1 2) (take-while (fn [x] (< x 3)) (range 10)))
(assert= (list 3 4) (drop-while (fn [x] (< x 3)) (range 5)))
(assert= true (every? even? [2 4 6]))
(assert= false (every? even? [2 3]))
(assert= true (some even? [1 2 3]))
(assert= nil (some even? [1 3 5]))
(assert= (list 1 :a 2 :b) (interleave [1 2] [:a :b]))
(assert= (list 1 :sep 2 :sep 3) (interpose :sep [1 2 3]))
(assert= (list (list 0 1) (list 2 3)) (partition 2 (range 5)))
(assert= (list 1 2 3) (distinct [1 2 1 3 2]))
(assert= (list 1 2) (butlast [1 2 3]))
(assert= {true [0 2] false [1 3]} (group-by even? (range 4)))
(assert= {:a 2 :b 1} (frequencies [:a :b :a]))
(assert= [3 1] ((juxt count first) [1 2 3]))
(assert= (list 2 3) (next [1 2 3]))
(assert= nil (next [1]))
(assert= [:a 1] (first {:a 1}))

; ── associative utilities ──
(assert= {:n 2} (update {:n 1} :n inc))
(assert= 3 (get-in {:a {:b 3}} [:a :b]))
(assert= :dflt (get-in {} [:a :b] :dflt))
(assert= {:a {:b 9}} (assoc-in {} [:a :b] 9))
(assert= {:a {:n 11}} (update-in {:a {:n 1}} [:a :n] + 10))
(assert= {:a 1} (select-keys {:a 1 :b 2} [:a :missing]))

; ── strings ──
(assert= "ABC" (str/upper-case "abc"))
(assert= "abc" (str/lower-case "ABC"))
(assert= "x" (str/trim "  x  "))
(assert= ["a" "b" "c"] (str/split "a,b,c" ","))
(assert= ["" "x"] (str/split ",x" ","))
(assert= "a-b-c" (str/join "-" ["a" "b" "c"]))
(assert= "abc" (str/join ["a" "b" "c"]))
(assert= true (str/starts-with? "hello" "he"))
(assert= true (str/ends-with? "hello" "lo"))
(assert= true (str/includes? "hello" "ell"))
(assert= false (str/includes? "hello" "xyz"))
(assert= true (str/blank? "  "))
(assert= false (str/blank? "x"))
(assert= "ell" (subs "hello" 1 4))
(assert= "llo" (subs "hello" 2))

; ── coercions ──
(assert= [1 2 3] (vec (list 1 2 3)))
(assert= "alpha" (name :alpha))
(assert= :beta (keyword "beta"))
(assert= true (symbol? (symbol "gamma")))
(assert= 3 (quot 7 2))
(assert= -3 (quot -7 2))

; ── control-flow macros ──
(assert= :two (case 2 1 :one 2 :two :other))
(assert= :other (case 99 1 :one :other))
(assert= :kw (case :k :k :kw :other))
(assert= 5 (if-let [x (get {:a 5} :a)] x :missing))
(assert= :missing (if-let [x (get {} :a)] x :missing))
(assert= 10 (when-let [x 5] (* x 2)))
(assert= nil (when-let [x nil] :never))
(def dots (atom 0))
(dotimes [i 4] (swap! dots + i))
(assert= 6 @dots)
(def seen (atom []))
(doseq [x [1 2 3]] (swap! seen conj x))
(assert= [1 2 3] @seen)
(def w (atom 0))
(while (< @w 5) (swap! w inc))
(assert= 5 @w)
(assert= (list 11 21 12 22) (for [x [1 2] y [10 20]] (+ x y)))
(assert= (list 1 4 9) (for [x [1 2 3]] (* x x)))

; ── batch 5-lite ──
(assert= (list [0 :a] [1 :b]) (map-indexed (fn [i x] [i x]) [:a :b]))
(assert= (list 0 2) (keep-indexed (fn [i x] (when (even? i) i)) [:a :b :c]))
(assert= (list (list 0 1) (list 2 3) (list 4)) (partition-all 2 (range 5)))
(assert= {:a 1 :b 2} (zipmap [:a :b] [1 2]))
(assert= {:a 4 :b 2} (merge-with + {:a 1} {:a 3 :b 2}))
(assert= 6 (reduce-kv (fn [acc k v] (+ acc v)) 0 {:a 1 :b 2 :c 3}))
(assert= (list 7 7 7) (repeatedly 3 (constantly 7)))
(assert= true (boolean 1))
(assert= false (boolean nil))
(assert= true (int? 3))
(assert= false (int? 3.5))
(assert= true (double? 3.5))
(def dlog (atom []))
(assert= 5 (doto 5 (->> (swap! dlog conj))))
(assert= [5] @dlog)
(assert= 8 (letfn [(f [x] (if (zero? x) 0 (+ 2 (g (dec x))))) (g [x] (f x))] (f 4)))
(assert= :ok (try (assert (= 1 1)) :ok))
(assert= true (string? (ex-message (try (assert (= 1 2)) (catch AssertionError e e)))))
(assert= [1 2 3] `[1 ~@(list 2 3)])   ; splice inside vector template

; ── HAMT engine ──

; big map: build, count, lookup, overwrite, dissoc back down
(def big (reduce (fn [m i] (assoc m i (* i i))) {} (range 2000)))
(assert= 2000 (count big))
(assert= 1024 (get big 32))
(assert= 3996001 (get big 1999))
(assert= :missing (get big 99999 :missing))
(assert= 2000 (count (assoc big 7 :changed)))       ; overwrite doesn't grow
(assert= :changed (get (assoc big 7 :changed) 7))
(assert= 49 (get big 7))                            ; original untouched
(def shrunk (reduce dissoc big (range 1000)))
(assert= 1000 (count shrunk))
(assert= false (contains? shrunk 500))
(assert= true (contains? shrunk 1500))
(assert= 0 (count (reduce dissoc big (range 2000))))

; structural sharing survives GC
(def base-m (reduce (fn [m i] (assoc m (keyword (str "k" i)) i)) {} (range 100)))
(def derived (assoc base-m :extra :v))
(gc)
(assert= 100 (count base-m))
(assert= 101 (count derived))
(assert= 50 (:k50 derived))

; mixed key types, hash/equality coherence
(def mixed {1 :int "1" :string :one :kw [1 2] :vec})
(assert= :int (get mixed 1))
(assert= nil (get mixed 1.0))                       ; (= 1 1.0) is false in Clojure: distinct keys
(assert= :string (get mixed "1"))
(assert= :vec (get mixed [1 2]))
(assert= :vec (get mixed (list 1 2)))               ; seq equality crosses types
(assert= 4 (count mixed))

; maps as keys (recursive hashing); map hash is order-independent
(def mk {{:a 1 :b 2} :found})
(assert= :found (get mk {:b 2 :a 1}))

; keys/vals/seq agree with each other
(def kvm {:a 1 :b 2 :c 3})
(assert= 3 (count (keys kvm)))
(assert= 6 (reduce + (vals kvm)))
(assert= (sort [:a :b :c]) (sort (keys kvm)))
(assert= true (every? (fn [[k v]] (= v (get kvm k))) (seq kvm)))

; duplicate literal keys are a reader error
; (checked manually: {:a 1 :a 2} => error: duplicate key in map literal)

; ── file IO round trip ──
(when clove-test-unix?
(spit "/tmp/clove-test.txt" "hello file")
(assert= "hello file" (slurp "/tmp/clove-test.txt"))
) ; end when-unix


; ── persistent vectors ──
(def bigv (reduce conj [] (range 5000)))
(assert= 5000 (count bigv))
(assert= 0 (nth bigv 0))
(assert= 31 (nth bigv 31))      ; tail boundary
(assert= 32 (nth bigv 32))      ; first tree leaf
(assert= 1023 (nth bigv 1023))  ; one level
(assert= 1024 (nth bigv 1024))  ; two levels
(assert= 4999 (nth bigv 4999))
(assert= 4999 (last bigv))
(def bv2 (assoc bigv 2500 :changed))
(assert= :changed (nth bv2 2500))
(assert= 2500 (nth bigv 2500))  ; persistence
(assert= 5000 (count bv2))
(def bv3 (conj bigv :end))
(assert= :end (nth bv3 5000))
(assert= 5000 (count bigv))
(gc)
(assert= 2500 (nth bigv 2500))  ; structural sharing survives GC
(assert= :changed (nth bv2 2500))
(assert= true (= (vec (range 100)) (reduce conj [] (range 100))))
(assert= [1 2 :x] (assoc [1 2] 2 :x))   ; assoc at len appends
; ── sets ──
(assert= true (set? #{1 2}))
(assert= true (contains? #{:a :b} :a))
(assert= false (contains? #{:a} :z))
(assert= :a (#{:a :b} :a))
(assert= nil (#{:a} :z))
(assert= :dflt (get #{:a} :z :dflt))
(assert= :a (get #{:a} :a))
(assert= true (= #{1 2 3} #{3 2 1}))
(assert= false (= #{1 2} #{1 2 3}))
(assert= 3 (count (conj #{1 2} 3 3)))
(assert= #{1 3} (disj #{1 2 3} 2))
(assert= #{1 2 3} (set [1 2 2 3 3]))
(assert= #{1 2 3} (set/union #{1 2} #{2 3}))
(assert= #{2 3} (set/intersection #{1 2 3} #{2 3 4}))
(assert= #{1 3} (set/difference #{1 2 3} #{2}))
(assert= #{1 2} (into #{} [1 1 2 2]))
(assert= (list 1 2 3) (sort (seq #{3 1 2})))
(assert= #{[1 2] {:a 1}} (conj #{[1 2]} {:a 1}))        ; composite elements
(assert= true (contains? #{[1 2]} (list 1 2)))           ; seq-equality keys
(def bigset (reduce conj #{} (range 1000)))
(assert= 1000 (count bigset))
(assert= true (contains? bigset 999))
(assert= 999 (count (disj bigset 500)))
(gc)
(assert= true (contains? bigset 500))                    ; original survives
(assert= (list 0 2 4) (filter bigset [0 1.5 2 4 9999.5]))  ; set as predicate fn
(def evens (set (range 0 10 2)))
(assert= (list 0 2 4) (filter evens [0 1 2 3 4 5]))

; ── regex ──
(assert= "123" (re-find #"\d+" "abc123def"))
(assert= "123" (re-find "\\d+" "abc123def"))      ; plain strings work too
(assert= nil (re-find #"\d+" "abcdef"))
(assert= "aaab" (re-matches #"a+b" "aaab"))
(assert= nil (re-matches #"a+b" "aaabc"))          ; must consume all input
(assert= ["bob@example" "bob" "example"] (re-find #"(\w+)@(\w+)" "mail: bob@example"))
(assert= (list "1" "22" "333") (re-seq #"\d+" "a1b22c333"))
(assert= "color" (re-find #"colou?r" "my color!"))
(assert= "colour" (re-find #"colou?r" "my colour!"))
(assert= "start" (re-find #"^start" "start here"))
(assert= nil (re-find #"^start" "false start"))
(assert= "end" (re-find #"end$" "the end"))
(assert= "Hello" (re-find #"[A-Z][a-z]+" "say Hello there"))
(assert= "xyz" (re-find #"[^0-9]+" "123xyz"))
(assert= ["abbac" "a"] (re-find #"(a|b)+c" "xabbac!"))
(assert= "" (re-find #"x*" "yyy"))                 ; empty match is a match
(assert= "aaa" (re-find #"a*" "aaab"))             ; greedy
(assert= "" (re-find #"a*?" "aaab"))               ; lazy
(assert= ["ab" nil] (re-find #"a(z)?b" "ab"))      ; unmatched group => nil
(assert= "a.b" (re-find #"a\.b" "xa.bx"))          ; escaped dot
(assert= "2026-06-10" (re-find #"\d\d\d\d-\d\d-\d\d" "on 2026-06-10 we"))
(assert= (list "cat" "cow") (re-seq #"c\w+" "cat dog cow"))
(assert= ["key=val" "key" "val"] (re-matches #"(\w+)=(\w+)" "key=val"))
(assert= "no space" (re-find #"\S+\s\S+" "no space"))

; ── format / replace / split ──
(assert= "cart has 3 items (99.50%)" (format "%s has %d items (%.2f%%)" "cart" 3 99.5))
(assert= "x=  5;" (format "x=%3d;" 5))
(assert= "ff" (format "%x" 255))
(assert= "a-b-c" (str/replace "a.b.c" "." "-"))          ; literal, not regex
(assert= "a<1>b<22>c" (re-replace "a1b22c" #"\d+" "<$0>"))
(assert= "smith, john" (re-replace "john smith" #"(\w+) (\w+)" "$2, $1"))
(assert= "cost: $5" (re-replace "cost: 5" #"(\d+)" "$$$1"))
(assert= ["a" "b" "c" "d"] (re-split "a1b22c333d" #"\d+"))
(assert= ["a" "b"] (re-split "a,b,," ","))               ; trailing empties dropped
(assert= ["" "a" "b"] (re-split ",a,b" ","))             ; leading empty kept

; ── condp / for modifiers ──
(assert= :three (condp = 3 1 :one 3 :three :other))
(assert= :other (condp = 9 1 :one :other))
(assert= :big (condp < 5 10 :small 3 :big :other))       ; (pred test expr)
(assert= :no-clause (try (condp = 9 1 :one) (catch Exception e :no-clause)))
(assert= (list 0 20) (for [x (range 4) :when (even? x) :let [y (* x 10)]] y))
(assert= (list [1 10] [1 20] [2 10] [2 20]) (for [x [1 2] y [10 20]] [x y]))
(assert= (list 3) (for [x [1 2 3] y [3] :when (= x y)] x))

; ── math / random ──
(assert= 4.0 (Math/sqrt 16))
(assert= 1024.0 (Math/pow 2 10))
(assert= 3.0 (Math/floor 3.7))
(assert= 4.0 (Math/ceil 3.2))
(assert= 4 (Math/round 3.6))
(assert= 5 (Math/abs -5))
(assert= 2.5 (Math/abs -2.5))
(assert= true (and (<= 0 (rand)) (< (rand) 1)))
(assert= true (every? (fn [_] (<= 0 (rand-int 10) 9)) (range 50)))
(assert= true (contains? #{1 2 3} (rand-nth [1 2 3])))
;; shuffle is a permutation, and actually reorders (was a (vec coll) stub)
(assert= (range 50) (sort (shuffle (range 50))))
(assert= true (vector? (shuffle '(1 2 3))))
(assert= [] (shuffle []))
(assert= true (< 1 (count (set (repeatedly 20 #(shuffle (range 10)))))))
;; add-watch on an atom fires (f key atom old new) on every change (was a no-op)
(assert= [[:k 0 1] [:k 1 10] [:k 10 15] [:k 15 3]]
         (let [a (atom 0) l (atom [])]
           (add-watch a :k (fn [k r o n] (when (identical? r a) (swap! l conj [k o n]))))
           (swap! a inc) (reset! a 10) (swap-vals! a + 5) (compare-and-set! a 15 3)
           (remove-watch a :k) (swap! a inc) @l))
(assert= 2 (let [a (atom 0) n (atom 0)]   ; two keys, both fire; re-adding a key replaces it
             (add-watch a :x (fn [& _] (swap! n inc))) (add-watch a :y (fn [& _] (swap! n inc)))
             (add-watch a :x (fn [& _] nil)) (swap! a inc) (+ @n (if (= 1 @a) 1 0))))
;; pop! on a transient vector removes the last element (was identity)
(assert= [1 2] (persistent! (pop! (transient [1 2 3]))))
(assert= (vec (range 31)) (persistent! (reduce (fn [t _] (pop! t)) (transient (vec (range 100))) (range 69))))
(assert= (vec (range 1023)) (persistent! (pop! (pop! (transient (vec (range 1025)))))))
(assert= [(vec (range 200)) (vec (range 100))]   ; pop! down, conj! back up; source untouched
         (let [v (vec (range 100)) t (reduce (fn [t _] (pop! t)) (transient v) (range 70))]
           [(persistent! (reduce conj! t (range 30 200))) v]))
(assert= "Can't pop empty vector" (try (pop! (transient [])) (catch IllegalStateException e (ex-message e))))
;; compare-and-set! compares by identity, as on the JVM (was =)
(assert= [false true] [(compare-and-set! (atom [1]) [1] 2) (let [v [1]] (compare-and-set! (atom v) v 2))])
;; special-symbol? knows the JVM special forms; macros like let are not special
(assert= [true false true true false] (mapv special-symbol? '[if let let* . foo]))
(assert= [true false true false]
         [(tagged-literal? (tagged-literal 'foo 1)) (tagged-literal? {:tag 'foo :form 1})
          (reader-conditional? (reader-conditional '(:clj 1) false)) (reader-conditional? nil)])
;; narrowing unchecked casts wrap like Java's (byte)/(short)/(char)
(assert= "[-56 -128 4464 -32768 \\A]"
         (pr-str [(unchecked-byte 200) (unchecked-byte 128) (unchecked-short 70000) (unchecked-short 32768) (unchecked-char 65601)]))
;; test runs :test metadata and reports :no-test when there is none
(assert= [:ok 1 :no-test] (let [n (atom 0)] [(test (with-meta (fn []) {:test #(swap! n inc)})) @n (test (fn []))]))
(assert= 3 (count (max-key count [1] [1 2 3] [1 2])))
(assert= [1] (min-key count [1] [1 2 3] [1 2]))

; ── threading variants ──
(assert= 6 (some-> {:a {:b 5}} :a :b inc))
(assert= nil (some-> {:a 1} :missing inc))           ; short-circuits on nil
(assert= nil (some-> nil inc))
(assert= (list 3 4) (some->> [1 2 3] (map inc) (filter (fn [x] (> x 2)))))
(assert= 11 (cond-> 10 true inc false (* 100)))
(assert= 1000 (cond-> 10 false inc true (* 100)))
(assert= 10 (cond-> 10))
(assert= (list 2 4) (cond->> (range 5) true (map inc) true (filter even?)))
(assert= 30 (as-> 5 x (* x 2) (+ x 20)))

; ── read-string / eval ──
(assert= 3 (eval (read-string "(+ 1 2)")))
(assert= (list '+ 1 2) (read-string "(+ 1 2)"))
(assert= [1 2] (read-string "[1 2]"))
(assert= 42 (eval 42))
(def evaled (eval (read-string "(defn dyn-fn [x] (* x 7))")))
(assert= 21 (dyn-fn 3))

; ── peek / pop / empty ──
(assert= 3 (peek [1 2 3]))
(assert= 1 (peek (list 1 2 3)))                      ; list peeks the front
(assert= [1 2] (pop [1 2 3]))
(assert= (list 2 3) (pop (list 1 2 3)))
(assert= 33 (count (pop (vec (range 34)))))          ; pop across tail boundary
(assert= 32 (peek (pop (vec (range 34)))))
(assert= [] (empty [1 2]))
(assert= {} (empty {:a 1}))
(assert= #{} (empty #{1}))
(assert= nil (empty nil))

; ── utilities ──
(assert= nil (not-empty []))
(assert= [1] (not-empty [1]))
(assert= (list 1 2 3 4) (flatten [1 [2 [3 4]]]))
(assert= 1 ((fnil inc 0) nil))
(assert= 6 ((fnil inc 0) 5))
(assert= 3 ((fnil + 0) nil 3))
(assert= [1 2 3] (doall [1 2 3]))
(assert= nil (dorun [1 2 3]))

; ── quality-pass regressions (regex/format/splice bugs) ──
(assert= (list "" "" "") (re-seq #"x*" "ab"))        ; empty matches at 0,1,2
(assert= (list "a" "a") (re-seq #"a" "aba"))
(assert= "-a-b-" (re-replace "ab" #"x*" "-"))        ; trailing empty match
(assert= :guarded (try (re-find #"(a+)+b" "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaac")
                       (catch Exception e :guarded)))  ; catastrophic backtracking
(assert= 1001 (count (format "%s!" (str/join (repeat 100 "0123456789")))))
(assert= #{3 9} (let [x 3] `#{~x 9}))                ; unquote in set templates
(assert= 6 (apply + #{1 2 3}))                       ; apply splices sets
(assert= 0 (apply + {}))                             ; and (empty) maps
(assert= 14 (apply + 1 2 [4 7]))

; ── symbol-cache / root-redefinition semantics ──
(defn cache-probe [] cached-global)        ; forward reference, resolved at call
(def cached-global 1)
(assert= 1 (cache-probe))                  ; first call fills the cache
(def cached-global 2)
(assert= 2 (cache-probe))                  ; redefinition seen through mutation
(defn cache-probe2 [cached-global] cached-global)
(assert= :local (cache-probe2 :local))     ; locals still shadow cached roots
(assert= 99 (let [cached-global 99] cached-global))
(assert= 2 cached-global)
(defn redefn-test [] :v1)
(defn redefn-test [] :v2)
(assert= :v2 (redefn-test))
(def fn-using-redef (fn [] (redefn-test)))
(defn redefn-test [] :v3)
(assert= :v3 (fn-using-redef))             ; calls see the latest def

; ── AoC-portability compat additions ──
(assert= (list \a \b \c) (seq "abc"))             ; strings seq into chars
(assert= nil (seq ""))
(assert= \h (first "hello"))
(assert= 42 (parse-long "42"))
(assert= -7 (parse-long "-7"))
(assert= nil (parse-long "4x"))
(assert= nil (parse-long ""))
(assert= 2.5 (parse-double "2.5"))
(assert= nil (parse-double "abc"))
(assert= (list (list 1 2) (list 2 3) (list 3 4)) (partition 2 1 [1 2 3 4]))
(assert= (list (list 1 2) (list 3 4)) (partition 2 [1 2 3 4 5]))
(assert= [(list 1 2) (list 3 4 5)] (split-at 2 [1 2 3 4 5]))
(assert= ["a" "b" "c"] (str/split-lines "a\nb\nc"))
(assert= ["x" "y"] (str/split-lines "x\r\ny"))
(assert= [3 4] (max-key count [1 2] [3 4]))          ; ties: LAST wins, like Clojure
(assert= :b (max-key (constantly 1) :a :b))
(assert= :b (min-key (constantly 1) :a :b))
(assert= {\l 2 \h 1 \e 1 \o 1} (frequencies (seq "hello")))

; ── perf round 2: recur spill path (>3 args goes to the heap) ──
(assert= 100014 (loop [a 1 b 2 c 3 d 4 e 5]
                  (if (< a 100000) (recur (inc a) b c d e) (+ a b c d e))))
(defn five-recur [a b c d e]
  (if (< a 1000) (recur (inc a) b c d e) (+ a b c d e)))
(assert= 1014 (five-recur 1 2 3 4 5))

; ── Tier 1 compat batch ──
(assert= (list 2 4 6) (map #(* % 2) [1 2 3]))
(assert= 7 (#(+ %1 %2) 3 4))
(assert= 6 (#(apply + %&) 1 2 3))
(assert= (list 2 3) (filter #(> % 1) [0 1 2 3]))
(assert= nil (ns my.ns (:require [clojure.string :as str])))
; (ns ...) now ENTERS the namespace (defs land under my.ns/) — leave it
; again so the rest of this suite stays in the flat globals
(clove/in-ns* nil)
(assert= nil (require '[clojure.string :as str]))
(defn docd "has a docstring" [x] (* x 2))
(assert= 42 (docd 21))
(defmacro docd-m "macro docstring" [x] `(+ ~x 1))
(assert= 4 (docd-m 3))
(assert= "a" (str \a))
(assert= " " (str \space))
(assert= "\n" (str \newline))
(assert= 3 (count (filter #(= % \a) (seq "banana"))))
; ── char type ──
(assert= true (char? \a))
(assert= false (char? "a"))                          ; a char is NOT a 1-char string
(assert= \h (first "hello"))                         ; first/nth/seq over strings yield chars
(assert= \l (nth "hello" 2))
(assert= \o (last "hello"))
(assert= \b (get "abc" 1))
(assert= 97 (int \a))
(assert= \a (char 97))
(assert= "abc" (apply str [\a \b \c]))               ; (str char) round-trips
(assert= \a (read-string (pr-str \a)))               ; readable char round-trips
(assert= \newline (read-string "\\newline"))
(assert= 233 (int \u00e9))                   ; \uXXXX hex codepoint
(assert= true (< (compare \a \b) 0))                 ; chars are comparable
(assert= (list \a \b \c) (sort "cab"))
(assert= nil (keyword \a))                            ; (keyword char) => nil, like Clojure
(assert= [1 2] ^:private [1 2])
(assert= {:private true} (meta ^:private [1 2]))
(assert= :ours #?(:clj :jvm :clove :ours :default :other))
(assert= :ours #?(:clj :jvm :cljc :ours :default :other))   ; the pre-rename feature name still works
(assert= :fallback #?(:clj :jvm :default :fallback))
(assert= 1 #?(:clj 1 :cljs 2))                       ; :clj is a last resort (load clj-only .cljc)
(assert= :p #?(:clj :j :default :p))                 ; but :default still beats :clj
; Clojure-compat gaps (found bringing up SCI)
(def ^:dynamic ^:no-doc ^:private *stacked-meta* 9)  ; stacked metadata on def
(assert= 9 *stacked-meta*)
(defprotocol Areable (area [s]))
(extend-protocol Areable                             ; grouped-by-type protocol extension
  :int (area [n] (* n n))
  :vector (area [v] (reduce + v)))
(assert= 16 (area 4))
(assert= 6 (area [1 2 3]))
; real deftype: mutable field (set!) + protocol method dispatch on the type
(defprotocol Bumpable (bump! [x]) (cur [x]))
(deftype Cntr [^:unsynchronized-mutable c]
  Bumpable (bump! [this] (set! c (inc c)) c) (cur [this] c))
(def cntr-inst (Cntr. 10))
(bump! cntr-inst) (bump! cntr-inst)
(assert= 12 (cur cntr-inst))
(assert= :Cntr (type cntr-inst))
(deftype CompatPt [^:mutable px py])
(assert= 2 (:py (CompatPt. 1 2)))                    ; immutable field: a direct value
(assert= 1 (deref (:px (CompatPt. 1 2))))            ; mutable field: an atom
(assert= nil (comment (this is ignored)))
(assert= 11 (loop [[a b] [1 10] acc 0] (if a (recur [b nil] (+ acc a)) acc)))
(assert= 6 (loop [{:keys [n total]} {:n 3 :total 0}]
             (if (zero? n) total (recur {:n (dec n) :total (+ total n)}))))

; ── lazy sequences ──
(assert= (list 0 1 2 3 4) (take 5 (range)))            ; infinite range
(assert= (list 1 2 4) (take 3 (iterate #(* % 2) 1)))
(assert= (list :x :x :x) (take 3 (repeat :x)))
(assert= (list 1 2 1 2 1 2) (take 6 (cycle [1 2])))
(assert= (list 0 1 4 9 16) (take 5 (map #(* % %) (range))))
(assert= (list 0 2 4) (take 3 (filter even? (range))))
(assert= 1024 (first (filter #(> % 1000) (iterate #(* 2 %) 1))))
(assert= 4950 (reduce + (take 100 (range))))
(assert= (list 1 2 0 1) (take 4 (concat [1 2] (range))))
(assert= (list 5 7 9) (map + [1 2 3] [4 5 6]))         ; 2-coll map
(assert= true (= (take 3 (range)) (list 0 1 2)))       ; eq across lazy/list
(assert= true (seq? (map inc [1])))
(assert= false (seq? [1]))
(assert= 3 (count (take 3 (range))))
(assert= nil (seq (take 0 (range))))
; call-by-need with CHUNKED realization (like Clojure: <=32 at a time)
(def lz-side (atom 0))
(def lz (map (fn [x] (swap! lz-side inc) x) [1 2 3]))
(assert= 0 @lz-side)                ; nothing runs at creation
(assert= 1 (first lz))
(assert= 3 @lz-side)                ; first realizes the whole (small) chunk
(def lz-side2 (atom 0))
(def lz2 (map (fn [x] (swap! lz-side2 inc) x) (range 100)))
(first lz2)
(assert= 32 @lz-side2)              ; exactly one chunk of a big seq
; threading macros still work (their expansions are lazy concats now)
(assert= (list 2 4) (->> (range 5) (map inc) (filter even?)))
(assert= (list 2 3 4) (take-while #(< % 5) (iterate inc 2)))
(assert= (list 7 7) (take 2 (repeatedly (constantly 7))))
(gc)
(assert= (list 2 3) (take 2 (rest lz)))                ; half-realized chain survives GC

; ── Tier 3: vars/binding, multimethods, protocols, records ──
(def *lvl* 1)
(defn lvl-probe [] *lvl*)
(assert= 99 (binding [*lvl* 99] (lvl-probe)))
(assert= 1 (lvl-probe))                                   ; restored
(assert= 1 (try (binding [*lvl* 5] (throw 1)) (catch Exception e (lvl-probe))))
(assert= 50 (binding [*lvl* 5] (with-redefs [*lvl* 50] (lvl-probe))))
(defmulti t3-area :shape)
(defmethod t3-area :rect [{:keys [w h]}] (* w h))
(defmethod t3-area :default [_] :unknown)
(assert= 12 (t3-area {:shape :rect :w 3 :h 4}))
(assert= :unknown (t3-area {:shape :blob}))
(defprotocol T3Speak (t3-speak [x]))
(extend-type :string (t3-speak [s] (str s "!")))
(extend-type :int (t3-speak [n] (str "n" n)))
(assert= "hi!" (t3-speak "hi"))
(assert= "n42" (t3-speak 42))
(assert= true (satisfies? T3Speak "x"))
(assert= false (satisfies? T3Speak []))
(assert= :no-method (try (t3-speak []) (catch Exception e :no-method)))
(defrecord T3Point [x y])
(def t3p (->T3Point 3 4))
(assert= 3 (:x t3p))
(assert= :T3Point (type t3p))
(assert= true (record? t3p))
(assert= false (record? {:plain 1}))
(extend-type :T3Point (t3-speak [p] (str (:x p) "," (:y p))))
(assert= "3,4" (t3-speak t3p))
(assert= :int (type 5))
(assert= :vector (type []))

; ── bughunt: lazy stragglers (used to hang on infinite seqs) ──
(assert= (list 2 3 4) (take 3 (drop 2 (range))))
(assert= (list 0 0 1) (take 3 (mapcat (fn [x] [x x]) (range))))
(assert= (list 0 :a 1 :a) (take 4 (interleave (range) (cycle [:a]))))
(assert= (list 3 4) (drop 2 [1 2 3 4]))          ; finite drop still right
(assert= (list 1 1 2 2) (mapcat (fn [x] [x x]) [1 2]))

; ── FFI (s7 cload model: generate glue, compile, dlopen) ──
(when clove-test-unix?  ; FFI/sh sections need cc + dlopen + a POSIX shell
(assert= 0 (:exit (sh "true")))
(assert= 1 (:exit (sh "false")))
(assert= "ping\n" (:out (sh "echo ping")))
;; children get the stack limit clove started with, not the 1 GB main()
;; raises for itself (threaded programs failed in pthread_create)
(let [own (:out (sh "ulimit -s"))]
  (assert= true (not= "1048576\n" own))
  (assert= own (:out (clojure.java.shell/sh "sh" "-c" "ulimit -s"))))
(ffi/define [[:double cos [:double]]
             [:double hypot [:double :double]]
             [:int abs [:int]]
             [:string getenv [:string]]]
            {:headers ["math.h" "stdlib.h" "unistd.h"] :libs "-lm"})
(assert= 1.0 (cos 0.0))
(assert= 5.0 (hypot 3.0 4.0))
(assert= 7 (abs -7))
(assert= true (string? (getenv "HOME")))

; ── libc.clj batteries + FFI :pointer/caching/NULL safety ──
(load-file "libc.clj")
(assert= true (> (getpid) 0))
(assert= true (file-exists? "clove.c"))
(assert= false (file-exists? "/no/such/path"))
(assert= nil (getenv "CLOVE_DEFINITELY_UNSET"))      ; NULL char* => nil
(assert= "fb" (env "CLOVE_DEFINITELY_UNSET" "fb"))
(setenv "CLOVE_T" "v" 1)
(assert= "v" (getenv "CLOVE_T"))
(assert= true (> (now-epoch) 1700000000))           ; :pointer arg (NULL) + ret
(assert= true (string? (cwd)))
(load-file "libc.clj")                              ; reload: cached, idempotent
(assert= true (> (getpid) 0))

; ── ffi/defstruct + json.clj ──
(ffi/defstruct timeval [[:int tv_sec] [:int tv_usec]] {:headers ["sys/time.h"]})
(ffi/define [[:int gettimeofday [:pointer :pointer]] [:void free [:pointer]]]
            {:headers ["sys/time.h" "stdlib.h"]})
(def tv (make-timeval))
(gettimeofday tv 0)
(assert= true (> (timeval-tv_sec tv) 1700000000))
(set-timeval-tv_sec! tv 42)
(assert= 42 (timeval-tv_sec tv))
(free tv)

; ── FFI :float + struct-by-value (the raylib enablers) ──
; :float marshals through as_double/mk_double with a (float) cast.
(ffi/define [[:float sqrtf [:float]] [:float powf [:float :float]]]
            {:headers ["math.h"] :libs "-lm"})
(assert= 4.0 (sqrtf 16.0))
(assert= 8.0 (powf 2.0 3.0))
; struct RETURN by value: div() returns div_t {int quot; int rem;} — comes
; back as a clove vector of the declared fields.
(ffi/define [["div_t" div [:int :int]]]
            {:headers ["stdlib.h"]
             :structs {"div_t" [[:int "quot"] [:int "rem"]]}})
(assert= [3 2] (div 17 5))
; struct ARG by value (via a temp header): a vector is destructured into the
; struct fields with nth_elem. Covers both struct arg and struct return.
(spit "/tmp/clove_test_ffi.h"
      (str "typedef struct { int r,g,b,a; } TColor;\n"
           "static inline int tc_luma(TColor c){ return (c.r+c.g+c.b)/3; }\n"
           "static inline TColor tc_gray(int v){ return (TColor){v,v,v,255}; }\n"))
(ffi/define [[:int "tc_luma" ["TColor"]] ["TColor" "tc_gray" [:int]]]
            {:headers ["clove_test_ffi.h"] :libs "-I/tmp"
             :structs {"TColor" [[:int "r"] [:int "g"] [:int "b"] [:int "a"]]}})
(assert= 100 (tc_luma [90 100 110 255]))
(assert= [42 42 42 255] (tc_gray 42))
) ; end when-unix

(load-file "json.clj")
(assert= {"a" [1 2.5 true nil]} (json/parse "{\"a\": [1, 2.5, true, null]}"))
(assert= {:a {:b [1 -3]}} (json/parse "{\"a\": {\"b\": [1, -3]}}" {:keywords? true}))
(assert= [1 2 3] (json/parse "[1,2,3]"))
(assert= "x\ny" (json/parse "\"x\\ny\""))
(assert= "{\"k\":[1,null,true]}" (json/write {"k" [1 nil true]}))
(assert= {:r [1 {:d true}]} (json/parse (json/write {:r [1 {:d true}]}) {:keywords? true}))
(assert= "\"a\\\"b\"" (json/write "a\"b"))
(assert= :bad (try (json/parse "{bad}") (catch Exception e :bad)))

; ── peg.clj: Janet-style PEGs ──
; Every (pattern, text) pair below was run through the real Janet binary
; (scratch differential harness, 2026-09-07); expected strings are Janet's
; answers re-encoded in Clojure print syntax. Only ASCII inputs here since
; Janet indexes bytes and clove indexes codepoints (checked separately).
(require '[peg :as peg])
(defn clove-peg-try [f] (try (pr-str (f)) (catch Exception e (str "ERR " (ex-message e)))))
(assert= "[\"12\" \"34\"]" (clove-peg-try (fn [] (peg/match '(* (<- :d+) "-" (<- :d+)) "12-34" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* (<- :d+) "-" (<- :d+)) "12-x" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(+ "foo" "bar" "qux") "quxxy" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(+ "foo" "bar" "qux") "spaz" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(* "f" "oo" "bar") "foobar" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(set "abc") "bar" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(set "abc") "foobar" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '3 "foobar" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '3 "fo" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '-3 "foo" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '-3 "fo" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(range "az") "apple" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(range "az") "0apple" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(range "af" "AF") "Fapple" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(any :d) "1234abc" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(some :d) "a1234abc" 0 1 :z))))
(assert= "[3]" (clove-peg-try (fn [] (peg/match '(* (repeat 3 :d) ($)) "122342" 0 1 :z))))
(assert= "[3]" (clove-peg-try (fn [] (peg/match '(* (3 :d) ($)) "122342" 0 1 :z))))
(assert= "[8]" (clove-peg-try (fn [] (peg/match '(* (at-least 3 :d) ($)) "12345678" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(at-least 3 :d) "12" 0 1 :z))))
(assert= "[3]" (clove-peg-try (fn [] (peg/match '(* (at-most 3 :d) ($)) "12345678" 0 1 :z))))
(assert= "[2]" (clove-peg-try (fn [] (peg/match '(* (at-most 3 :d) ($)) "12asdf" 0 1 :z))))
(assert= "[5]" (clove-peg-try (fn [] (peg/match '(* (between 3 5 :d) ($)) "123456a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(between 3 5 :d) "12a3456" 0 1 :z))))
(assert= "[0]" (clove-peg-try (fn [] (peg/match '(* (opt :d) ($)) "a122342" 0 1 :z))))
(assert= "[1]" (clove-peg-try (fn [] (peg/match '(* (? :d) ($)) "122342" 0 1 :z))))
(assert= "[4]" (clove-peg-try (fn [] (peg/match '(* (if :d :d+) ($)) "1234" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(if :a :d+) "1234" 0 1 :z))))
(assert= "[4]" (clove-peg-try (fn [] (peg/match '(* (if "12" :d+) ($)) "1234" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(if "12" :d+) "01234" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(if-not :d :d+) "1234" 0 1 :z))))
(assert= "[4]" (clove-peg-try (fn [] (peg/match '(* (if-not :a :d+) ($)) "1234" 0 1 :z))))
(assert= "[5]" (clove-peg-try (fn [] (peg/match '(* (if-not "12" :d+) ($)) "01234" 0 1 :z))))
(assert= "[0]" (clove-peg-try (fn [] (peg/match '(* (look 4 :d) ($)) "123456" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(look 4 :d) "1234a6" 0 1 :z))))
(assert= "[0]" (clove-peg-try (fn [] (peg/match '(* (> 4 :d) ($)) "abcd1e" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(to :d) "abcde" 0 1 :z))))
(assert= "[5]" (clove-peg-try (fn [] (peg/match '(* (to :d) ($)) "abcde1234" 0 1 :z))))
(assert= "[0]" (clove-peg-try (fn [] (peg/match '(* (to :d) ($)) "1" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(thru :d) "abcde" 0 1 :z))))
(assert= "[6]" (clove-peg-try (fn [] (peg/match '(* (thru :d) ($)) "abcde1234" 0 1 :z))))
(assert= "[1]" (clove-peg-try (fn [] (peg/match '(* (thru :d) ($)) "1" 0 1 :z))))
(assert= "[\"1\" \"5\"]" (clove-peg-try (fn [] (peg/match '(* (<- :d) :a+ (<- :d)) "1abc5" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* :a+ (<- :d) :a+) "abc12def" 0 1 :z))))
(assert= "[[\"1\" \"a\"]]" (clove-peg-try (fn [] (peg/match '(group (* (<- :d) (<- :a))) "1a" 0 1 :z))))
(assert= "[[\"a\" [\"b\"]]]" (clove-peg-try (fn [] (peg/match '(group (* (<- "a") (group (<- "b")))) "ab" 0 1 :z))))
(assert= "[[]]" (clove-peg-try (fn [] (peg/match '(group (any (<- 1))) "" 0 1 :z))))
(assert= "[[]]" (clove-peg-try (fn [] (peg/match '(group "a" :g) "a" 0 1 :z))))
(assert= "[[] []]" (clove-peg-try (fn [] (peg/match '(* (group "a" :g) (-> :g)) "a" 0 1 :z))))
(assert= "[\"lit\"]" (clove-peg-try (fn [] (peg/match '(replace (* (<- :d) (<- :a)) "lit") "1a" 0 1 :z))))
(assert= "[nil]" (clove-peg-try (fn [] (peg/match '(replace (<- :d) {"1" :x}) "2" 0 1 :z))))
(assert= "[:x]" (clove-peg-try (fn [] (peg/match '(replace (<- :d) {"1" :x}) "1" 0 1 :z))))
(assert= "[\"b\"]" (clove-peg-try (fn [] (peg/match '(replace "a" "b") "a" 0 1 :z))))
(assert= "[\"z\" \"z\"]" (clove-peg-try (fn [] (peg/match '(* (replace (<- "a") "z" :t) (-> :t)) "a" 0 1 :z))))
(assert= "[1]" (clove-peg-try (fn [] (peg/match '(constant 1) "12" 0 1 :z))))
(assert= "[:foo 0]" (clove-peg-try (fn [] (peg/match '(* (constant :foo) ($)) "12" 0 1 :z))))
(assert= "[2]" (clove-peg-try (fn [] (peg/match '(* :d+ (position)) "12" 0 1 :z))))
(assert= "[9]" (clove-peg-try (fn [] (peg/match '(* (some (* :d :a :d)) ($)) "1a23a45a5foo" 0 1 :z))))
(assert= "[1 2 1 2]" (clove-peg-try (fn [] (peg/match '(* (line) "\n" (line) (column) "x" (column)) "\nx" 0 1 :z))))
(assert= "[2 3]" (clove-peg-try (fn [] (peg/match '(* (any 1) (line) (column)) "a\nbc" 0 1 :z))))
(assert= "[4 1]" (clove-peg-try (fn [] (peg/match '(* (some (+ :d :s)) (line) (column)) "1\n2\n345\n" 0 1 :z))))
(assert= "[1]" (clove-peg-try (fn [] (peg/match '(column) "ab" 0 1 :z))))
(assert= "[\"15a\"]" (clove-peg-try (fn [] (peg/match '(accumulate (* (<- :d) (constant 5) (<- :a))) "1a" 0 1 :z))))
(assert= "[\"1a\"]" (clove-peg-try (fn [] (peg/match '(% (* (<- :d) (<- :a))) "1a" 0 1 :z))))
(assert= "[\"\"]" (clove-peg-try (fn [] (peg/match '(accumulate "a") "a" 0 1 :z))))
(assert= "[\"15a\" \"15a\"]" (clove-peg-try (fn [] (peg/match '(* (accumulate (* (<- :d) (constant 5) (<- :a)) :t) (-> :t)) "1a" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(* (drop (<- :d)) (<- :a)) "1a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* (drop (<- "a" :x)) (-> :x)) "a" 0 1 :z))))
(assert= "[\"1\" \"1\" \"1\"]" (clove-peg-try (fn [] (peg/match '(* (<- :d :x) (backref :x) (-> :x)) "1" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(-> :x) "" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(* (<- 1 :t) (backmatch :t)) "aa" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* (<- 1 :t) (backmatch :t)) "ab" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* (<- 1) (<- 1) (backmatch)) "aba" 0 1 :z))))
(assert= "[\"a\" \"b\"]" (clove-peg-try (fn [] (peg/match '(* (<- 1) (<- 1) (backmatch)) "abb" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(backmatch) "a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* (constant 5) (backmatch)) "5" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(* (<- (any (if-not "b" 1))) "b" (backmatch)) "aba" 0 1 :z))))
(assert= "[42]" (clove-peg-try (fn [] (peg/match '(number :d+) "42" 0 1 :z))))
(assert= "[1.5]" (clove-peg-try (fn [] (peg/match '(number (* :d+ "." :d+)) "1.5" 0 1 :z))))
(assert= "[255]" (clove-peg-try (fn [] (peg/match '(number :h+ 16) "ff" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(number :h+ 16) "-1a" 0 1 :z))))
(assert= "[12]" (clove-peg-try (fn [] (peg/match '(number :d+ nil :t) "12" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(number :a+) "abc" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(nth 1 (* (<- :d) (<- :a))) "1a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(nth 5 (<- "a")) "a" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(only-tags (* (<- "a" :x) (<- "b"))) "ab" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(* (only-tags (* (<- "a" :x) (<- "b"))) (-> :x)) "ab" 0 1 :z))))
(assert= "[\"a\" \"a\"]" (clove-peg-try (fn [] (peg/match '(unref (* (<- "a" :x) (-> :x))) "a" 0 1 :z))))
(assert= "[\"a\" \"b\" \"a\"]" (clove-peg-try (fn [] (peg/match '(* (<- "a" :x) (unref (<- "b" :x)) (-> :x)) "ab" 0 1 :z))))
(assert= "[\"a\" \"b\" \"b\"]" (clove-peg-try (fn [] (peg/match '(* (unref (* (<- "a" :x) (<- "b" :y)) :x) (-> :y)) "ab" 0 1 :z))))
(assert= "[\"a\" \"b\" \"c\" \"a\" \"c\"]" (clove-peg-try (fn [] (peg/match '(* (<- "a" :x) (unref (* (<- "b" :x) (<- "c" :y)) :x) (-> :x) (-> :y)) "abc" 0 1 :z))))
(assert= "[1]" (clove-peg-try (fn [] (peg/match '(argument 0) "" 0 1 :z))))
(assert= "[:z :z]" (clove-peg-try (fn [] (peg/match '(* (argument 1 :q) (-> :q)) "" 0 1 :z))))
(assert= "[nil]" (clove-peg-try (fn [] (peg/match '(argument 3) "" 0 1 :z))))
(assert= "[\"abc\" \"a\" \"bc\"]" (clove-peg-try (fn [] (peg/match '(sub (<- :a+) (* (<- 1) (<- (any 1)))) "abc1" 0 1 :z))))
(assert= "[3]" (clove-peg-try (fn [] (peg/match '(* (sub "abc" "a") ($)) "abcd" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(sub "abc" "x") "abcd" 0 1 :z))))
(assert= "[\"a\" \"b\" \"\" \"c\"]" (clove-peg-try (fn [] (peg/match '(split "," (<- (any (if-not "," 1)))) "a,b,,c" 0 1 :z))))
(assert= "[\"a\" \"b\" \"\"]" (clove-peg-try (fn [] (peg/match '(split "," (<- (any 1))) "a,b," 0 1 :z))))
(assert= "[\"\"]" (clove-peg-try (fn [] (peg/match '(split "," (<- (any 1))) "" 0 1 :z))))
(assert= "[\"a\" \"b\" \"c\" 6]" (clove-peg-try (fn [] (peg/match '(* (split "," (<- :a)) ($)) "a,b,cd" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(split "," (<- :a)) "a,1" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(some (any "a")) "" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(some (any "a")) "aaa" 0 1 :z))))
(assert= "[\"aaa\"]" (clove-peg-try (fn [] (peg/match '(some (<- (any "a"))) "aaa" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(repeat 2 "") "x" 0 1 :z))))
(assert= "[\"aa\" \"\" 2]" (clove-peg-try (fn [] (peg/match '(* (repeat 2 (<- (any "a"))) ($)) "aax" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(at-most 0 "a") "a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(between 2 1 "a") "aaa" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(any "") "aaa" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(* "a" -1) "a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* "a" -1) "ab" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '"" "" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(not "a") "" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(! "a") "a" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(* (not (<- "b")) (<- "a")) "a" 0 1 :z))))
(assert= "[\"a\" \"a\"]" (clove-peg-try (fn [] (peg/match '(* (look 0 (<- "a")) (<- "a")) "a" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(if (<- "a") "a") "a" 0 1 :z))))
(assert= "[\"a\"]" (clove-peg-try (fn [] (peg/match '(if-not (<- "b") (<- "a")) "a" 0 1 :z))))
(assert= "[\"a\" \"a\"]" (clove-peg-try (fn [] (peg/match '(* (if-not "b" (<- "a" :t)) (-> :t)) "a" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '(thru -1) "ab" 0 1 :z))))
(assert= "[\"ab\"]" (clove-peg-try (fn [] (peg/match '(<- (to -1)) "ab" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '{:main (* :x -1) :x (any (+ "a" :y)) :y "b"} "abab" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '{:main (* :x -1) :x (any (+ "a" :y)) :y "b"} "abac" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '{:main (some :x) :x {:main "a"}} "aa" 0 1 :z))))
(assert= "[]" (clove-peg-try (fn [] (peg/match '{:main (* :d :s+ :w+ :S -1)} "1 ab!" 0 1 :z))))
(assert= "[1 2 2]" (clove-peg-try (fn [] (peg/match '(* (constant 1 :t) (constant 2 :t) (-> :t)) "" 0 1 :z))))
(assert= "[\"a\" \"bc\"]" (clove-peg-try (fn [] (peg/match '(* (<- "a") (+ (* (<- "b") "z") (<- "bc"))) "abc" 0 1 :z))))
(assert= "[\"a\" \"a\"]" (clove-peg-try (fn [] (peg/match '(* (<- "a" :x) (+ (* (<- "b" :x) "z") (-> :x))) "ab" 0 1 :z))))
(assert= "[\"b1\"]" (clove-peg-try (fn [] (peg/match `(cmt (* (<- :d) (<- :a)) ~(fn [d a] (str a d))) "1b" 0 1 :z))))
(assert= "[0]" (clove-peg-try (fn [] (peg/match `(cmt "a" ~(fn [] 0)) "a" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match `(cmt "a" ~(fn [] nil)) "a" 0 1 :z))))
(assert= "[:r]" (clove-peg-try (fn [] (peg/match `(replace :d ~(fn [] :r)) "2" 0 1 :z))))
(assert= "[\"2+a\"]" (clove-peg-try (fn [] (peg/match `(replace (* (<- :d) (<- :a)) ~(fn [d a] (str d "+" a))) "2a" 0 1 :z))))
(assert= "[\"key\" \"value\"]" (clove-peg-try (fn [] (peg/match '(* (<- :w+) :s* "=" :s* (<- :w+)) "key = value" 0 1 :z))))
(assert= "[[\"a\" [\"b\" \"c\"] \"d\"]]" (clove-peg-try (fn [] (peg/match '{:main (* :ws :expr -1) :ws :s* :expr (+ :list :atom) :atom (* (<- :w+) :ws) :list (group (* "(" :ws (any :expr) ")" :ws))} "(a (b c) d)" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '{:main (* :ws :expr -1) :ws :s* :expr (+ :list :atom) :atom (* (<- :w+) :ws) :list (group (* "(" :ws (any :expr) ")" :ws))} "(a (b c d)" 0 1 :z))))
(assert= "[\"12\"]" (clove-peg-try (fn [] (peg/match '(* (<- :d+ :n) "," (backmatch :n)) "12,12" 0 1 :z))))
(assert= "nil" (clove-peg-try (fn [] (peg/match '(* (<- :d+ :n) "," (backmatch :n)) "12,13" 0 1 :z))))
(assert= "[\"1\" \"22\"]" (clove-peg-try (fn [] (peg/match '(any (+ (<- :d+) 1)) "a1b22c" 0 1 :z))))
(assert= "[\"END\"]" (clove-peg-try (fn [] (peg/match '(* (any (* (not "END") 1)) (<- "END")) "xx END" 0 1 :z))))
(assert= "ERR a" (clove-peg-try (fn [] (peg/match '(error (<- "a")) "a" 0 1 :z))))
(assert= "ERR match error at line 1, column 2" (clove-peg-try (fn [] (peg/match '(* "a" (error)) "ab" 0 1 :z))))
(assert= "ERR match error at line 1, column 1" (clove-peg-try (fn [] (peg/match '(error) "" 0 1 :z))))
; API surface beyond match
(assert= 2 (peg/find "na" "banana"))
(assert= nil (peg/find "z" "banana"))
(assert= 5 (peg/find '(* "a" -1) "banana"))
(assert= [1 3 5] (peg/find-all "a" "banana"))
(assert= [0 1] (peg/find-all "" "ab"))
(assert= "b[an]ana" (peg/replace "an" (fn [m] (str "[" m "]")) "banana"))
(assert= "bANANa" (peg/replace-all "an" "AN" "banana"))
(assert= "-a-b" (peg/replace-all "" "-" "ab"))
(assert= "-b--b" (peg/replace-all '(any "a") "-" "baab"))
(assert= "bnn" (peg/replace-all "a" "" "banana"))
(assert= "a<1|1>b<22|1>" (peg/replace-all '(<- :d+) (fn [m & caps] (str "<" m "|" (count caps) ">")) "a1b22"))
(assert= "banana" (peg/replace "z" "y" "banana"))
(let [m (peg/compile '(* (<- :w+) "=" (number :d+)))]      ; compiled = a fn, also accepted by the API
  (assert= ["k" 7] (m "k=7"))
  (assert= ["k" 7] (m "xk=7" 1))
  (assert= ["k" 7] (peg/match m "k=7"))
  (assert= 2 (peg/find m "a,k=7")))
; vectors work like lists; '"x" inside a quoted pattern is (quote "x") = capture
(assert= ["ab"] (peg/match '[* [<- "ab"]] "ab"))
(assert= ["b"] (peg/match '(* "a" '"b") "ab"))
; codepoint positions (Janet would say 3 / "\xC3" here)
(assert= ["a" 2] (peg/match '(* "é" (<- 1) ($)) "éa"))
(assert= ["a" "é"] (peg/match '(any (<- 1)) "aé"))
(assert= ["é" "ö"] (peg/match '(* (<- (set "éö")) (<- (range "àü"))) "éö"))
(assert= [3 4] (peg/find-all "é" "abcéé"))
(assert= "ab-c" (peg/replace "é" "-" "abéc"))
; error reporting: (error) carries position data; bad patterns fail at compile
(assert= {:type :peg/error :position 1 :line 1 :column 2 :capture nil}
         (try (peg/match '(* "a" (error)) "ab") (catch Exception e (ex-data e))))
(assert= "ERR unknown peg combinator: frob" (clove-peg-try (fn [] (peg/match '(frob 1) "x"))))
(assert= "ERR (any ...): expected 1 arguments, got 2" (clove-peg-try (fn [] (peg/match '(any 1 2) "x"))))
(assert= "ERR grammar: no :main rule" (clove-peg-try (fn [] (peg/match '{:x 1} "x"))))
; a recursive grammar over deep input (no C-stack recursion per repetition)
(assert= 20000 (count (peg/match '(any (<- :d)) (apply str (repeat 20000 "7")))))
(assert= [[[[]]]] (peg/match '{:main :l :l (group (* "(" (any :l) ")"))} "((()))"))
; .startsWith with an offset (String.startsWith(prefix, toffset)) — what the peg literal matcher uses
(assert= true (.startsWith "héllo" "llo" 2))
(assert= false (.startsWith "héllo" "llo" 1))
(assert= false (.startsWith "ab" "b" 5))
(assert= true (clove/str-starts-at? "héllo" "" 5))
(assert= false (clove/str-starts-at? "héllo" "" 6))
; non-ASCII string indexing walks a cursor (forward, backward, dirty bytes)
(let [u "aébé"]
  (assert= [\a \é \b \é] (mapv #(nth u %) (range 4)))
  (assert= [\é \b \é \a] (mapv #(nth u %) [3 2 1 0]))
  (assert= [\b \a \é \é] (mapv #(nth u %) [2 0 3 1]))
  (assert= "éb" (subs u 1 3))
  (assert= 3 (str/index-of u "é" 2)))
(let [d (str "a" (char 128) "b" "é" "c")]                    ; stray continuation byte: never step back
  (assert= 5 (count d))
  (assert= [\c \é \b \a] (mapv #(nth d %) [4 3 2 0]))
  (assert= "é" (subs d 3 4)))
(assert= "a\bb" (str "a" "\b" "b"))                  ; reader \b \f escapes

; ── transient vectors ──
(def tv-base (vec (range 100)))
(def tv-done (persistent! (reduce conj! (transient tv-base) (range 100 200))))
(assert= 200 (count tv-done))
(assert= 150 (nth tv-done 150))
(assert= 100 (count tv-base))                       ; original untouched
(def tv-t (transient tv-base))
(assoc! tv-t 50 :edited)
(def tv-done2 (persistent! tv-t))
(assert= :edited (nth tv-done2 50))
(assert= 50 (nth tv-base 50))                       ; structural sharing intact
(assert= :dead (try (conj! tv-t 1) (catch Exception e :dead)))
(assert= :dead (try (assoc! tv-t 0 1) (catch Exception e :dead)))
(assert= [0 1 2] (persistent! (conj! (conj! (conj! (transient []) 0) 1) 2)))
(assert= 1002 (count (into [1 2] (range 1000))))    ; into fast path
(assert= 5000 (count (persistent! (reduce conj! (transient []) (range 5000)))))
(def tv-gc (transient (vec (range 64))))
(conj! tv-gc :x)
(gc)
(assert= :x (nth tv-gc 64))                         ; transient survives GC
(assert= 65 (count (persistent! tv-gc)))

; ── int coercion + *args* ──
(assert= 97 (int \a))
(assert= 65 (int "A"))
(assert= 3 (int 3.7))
; conformance-corpus catches: gaps found by fuzz/conformance.txt
(assert= '((1 2 3) (3 4 5) (5)) (partition-all 3 2 [1 2 3 4 5]))
(assert= '(1 :a "x" 2 :b "y") (interleave [1 2] [:a :b] ["x" "y"]))
(assert= '(1 2 3) (interleave [1 2 3]))
(assert= [[1 2] [3]] (into [] (partition-all 2) [1 2 3]))   ; xf arity intact
(assert= "AB" (.toUpperCase "ab"))
(assert= "ab" (.toLowerCase "AB"))
(assert= 1/2 (rationalize 0.5))
(assert= 1/10 (rationalize 0.1))
(assert= -3/4 (rationalize -0.75))
(assert= 3/200000 (rationalize 1.5E-5))
(assert= 2 (rationalize 2))
(assert= 1/3 (rationalize 1/3))
; range element types follow start/step promotion, end only bounds (JVM parity)
(assert= '(0 1 2) (range 2.5))
(assert= '(0 1 2) (range 0 2.5))
(assert= '(0 0.25 0.5 0.75) (range 0 1 0.25))
(assert= '(0.5 1.5 2.5) (range 0.5 3))
(assert= '(0 0.5 1.0 1.5) (range 0 2 0.5))
(assert= 0 (first (range 0 2 0.5)))                  ; int start stays an int
(assert= 0.5 (second (range 0 2 0.5)))
(assert= 42 (int 42))
(assert= [] *args*)                                  ; no args to the test run
(assert= "abc" (str/join "" (map (fn [c] c) (seq "abc"))))

; ── JIT: numeric functions compiled to native C ──
(when clove-test-unix?  ; jit/compile! shells out to cc
(load-file "jit.clj")
(jit/defn jit-fib [n] (if (< n 2) n (+ (jit-fib (- n 1)) (jit-fib (- n 2)))))
(def jit-interp-answer (jit-fib 20))
(jit/compile! 'jit-fib)
(assert= jit-interp-answer (jit-fib 20))            ; identical semantics
(assert= 6765 (jit-fib 20))
(jit/defn jit-sum [n] (loop [i 0 acc 0] (if (< i n) (recur (inc i) (+ acc i)) acc)))
(jit/compile! 'jit-sum)
(assert= 4999950000 (jit-sum 100000))
(jit/defn jit-gcd [a b] (if (zero? b) a (jit-gcd b (mod a b))))
(jit/compile! 'jit-gcd)
(assert= 6 (jit-gcd 48 18))
(jit/defn jit-lets [x] (let [a (* x 2) b (+ a 1)] (- b x)))
(jit/compile! 'jit-lets)
(assert= 11 (jit-lets 10))
(assert= :arity (try (jit-fib 1 2) (catch Exception e :arity)))
(assert= :not-int (try (jit-fib 2.5) (catch Exception e :not-int)))
(jit/defn jit-no [s] (str s "!"))                   ; outside the subset
(assert= :unsupported (try (jit/compile! 'jit-no) (catch Exception e :unsupported)))
(assert= "still works!" (jit-no "still works"))     ; interpreted version intact
; ^long/^double hints: unboxed doubles, hinted params and return
(assert= {:tag 'double} (meta '^double x))          ; reader keeps hints on symbols
(jit/defn ^double jit-dist [^double x ^double y] (Math/sqrt (+ (* x x) (* y y))))
(def jit-dist-interp (jit-dist 3.0 4.0))
(jit/compile! 'jit-dist)
(assert= jit-dist-interp (jit-dist 3.0 4.0))        ; identical semantics
(assert= 5.0 (jit-dist 3 4))                        ; int args coerce to double params
(jit/defn ^double jit-harm [^long n]                ; mixed loop: long counter, double acc
  (loop [i 1 acc 0.0] (if (> i n) acc (recur (inc i) (+ acc (/ 1.0 i))))))
(def jit-harm-interp (jit-harm 50))
(jit/compile! 'jit-harm)
(assert= jit-harm-interp (jit-harm 50))
(jit/defn jit-avg [^double a ^double b] (/ (+ a b) 2.0))
(def jit-avg-interp (jit-avg 1.0 2.0))              ; no ret hint: return type inferred
(jit/compile! 'jit-avg)
(assert= jit-avg-interp (jit-avg 1.0 2.0))
(jit/defn jit-geo [^double q ^long n] (if (zero? n) 1.0 (* q (jit-geo q (dec n)))))
(def jit-geo-interp (jit-geo 0.5 10))               ; inference through self-recursion
(jit/compile! 'jit-geo)
(assert= jit-geo-interp (jit-geo 0.5 10))
(jit/defn ^long jit-truncr [^double x] (+ x 1))     ; ^long ret on a double body: rejected
(assert= :badret (try (jit/compile! 'jit-truncr) (catch Exception e :badret)))
(jit/defn jit-negl [^double x] (long (- x)))        ; casts + unary minus
(jit/compile! 'jit-negl)
(assert= -3 (jit-negl 3.7))
(jit/defn jit-fbad [^float x] x)                    ; only ^long/^double allowed
(assert= :badhint (try (jit/compile! 'jit-fbad) (catch Exception e :badhint)))
(jit/defn jit-idiv [a b] (/ a b))                   ; / needs a double operand
(assert= :intdiv (try (jit/compile! 'jit-idiv) (catch Exception e :intdiv)))
(jit/defn jit-drem [^double a] (rem a 2))           ; rem/quot/mod stay integer-only
(assert= :drem (try (jit/compile! 'jit-drem) (catch Exception e :drem)))
; compiled code answers exactly as the interpreted fn does, errors included
(defn jit-run [f & args]
  (try (pr-str (apply f args))
       (catch Exception e [(.getSimpleName (class e)) (ex-message e)])))
(defmacro jit-same [nm params body & arg-lists]
  `(do (jit/defn ~nm ~params ~body)
       (let [before# (mapv (fn [a#] (apply jit-run ~nm a#)) [~@arg-lists])]
         (jit/compile! '~nm)
         (assert= before# (mapv (fn [a#] (apply jit-run ~nm a#)) [~@arg-lists])))))
(jit-same jit-shadow [x] (let [x (inc x)] x) [5])          ; read the new x's init, not itself
(jit-same jit-lt [x] (< x 3) [1] [5])                       ; booleans, not 1/0
(jit-same jit-truthy [x] (if (rem x 2) 10 20) [4])          ; 0 is truthy
(jit-same jit-eqmix [x] (if (= x 1.0) 1 2) [1])             ; (= 1 1.0) is false
(jit-same jit-eqd [^double x] (= x 1.0) [1.0])
(jit-same jit-max3 [a b c] (max a b c) [1 2 9] [9 2 1])     ; every argument counts
(jit-same jit-maxnan [^double x ^double y] (max x y) [1.0 ##NaN] [##NaN 1.0])
(jit-same jit-sq [x] (* x x) [3] [4000000000])              ; overflow throws
(jit-same jit-inc [x] (inc x) [1] [Long/MAX_VALUE])
(jit-same jit-neg [x] (- x) [1] [Long/MIN_VALUE])
(jit-same jit-mixadd [a ^double b c] (+ a c b) [Long/MAX_VALUE 1.0 1] [1 1.0 1])
(jit-same jit-quot [a b] (quot a b) [7 2] [7 0] [Long/MIN_VALUE -1])  ; no SIGFPE
(jit-same jit-rem [a b] (rem a b) [7 0] [Long/MIN_VALUE -1])
(jit-same jit-mod [a b] (mod a b) [-7 2] [7 0])
(jit-same jit-long [^double x] (long x) [-2.9] [##NaN])
(jit-same jit-inf [^double x] (+ x ##Inf) [1.0])             ; ##Inf/##NaN literals compile
(jit-same jit-noargs [] (+ (+) (*)) [])
(jit-same jit-names [a-b a_b] (- a-b a_b) [5 3])
(jit-same jit-loopseq [n] (loop [i 0 j (+ i 1) acc 0] (if (< i n) (recur (inc i) (inc j) (+ acc j)) acc)) [5])
(jit-same jit-inloop [n] (if (< n 2) n (loop [i 0 s 0] (if (< i 2) (recur (inc i) (+ s (jit-inloop (- n 1 i)))) s))) [10])
(jit-same jit-pred [n] (if (zero? n) true (if (= n 1) false (jit-pred (- n 2)))) [10] [7])
(jit-same jit-not [a] (not (zero? a)) [0] [3])
(assert= [(first (jit-run (fn [x] (long x)) 1e30)) true]    ; out-of-range cast throws too
         (let [r (jit-run jit-long 1e30)] [(first r) (str/starts-with? (second r) "Value out of range for long")]))
; forms whose compiled answer could not match: rejected, the interpreted fn stays
(jit/defn jit-ifmix [x] (if (< x 0) 0 (Math/sqrt x)))       ; long or double by value
(assert= :ifmix (try (jit/compile! 'jit-ifmix) (catch Exception e :ifmix)))
(jit/defn jit-noelse [x] (if (< x 0) 1))                    ; nil when false
(assert= :noelse (try (jit/compile! 'jit-noelse) (catch Exception e :noelse)))
(jit/defn jit-minmix [a ^double b] (min a b))
(assert= :minmix (try (jit/compile! 'jit-minmix) (catch Exception e :minmix)))
(jit/defn jit-recurd [x] (loop [y 0] (if (< y 3) (recur (+ y 0.5)) y)))
(assert= :recurd (try (jit/compile! 'jit-recurd) (catch Exception e :recurd)))
(assert= 3.0 (jit-recurd 1))
) ; end when-unix

; ── vendor: deps.edn resolution against local fixtures (no network) ──
(def clove-test-vendor?
  (and clove-test-unix?
       (zero? (:exit (sh "command -v git && command -v zip && command -v unzip && command -v curl")))))
(when-not clove-test-vendor? (println "SKIP: vendor deps.edn section (needs git/zip/unzip/curl)"))
(when clove-test-vendor?
(require 'fs)
; pure pom parsing: compile+runtime kept; test/optional/property-versioned/clojure skipped
(assert= '[[g/a {:mvn/version "1"}] [g/r {:mvn/version "2"}]]
         (vec (clove/pom-parse-deps* (str "<project><dependencies>"
              "<dependency><groupId>g</groupId><artifactId>a</artifactId><version>1</version></dependency>"
              "<dependency><groupId>g</groupId><artifactId>t</artifactId><version>1</version><scope>test</scope></dependency>"
              "<dependency><groupId>g</groupId><artifactId>o</artifactId><version>1</version><optional>true</optional></dependency>"
              "<dependency><groupId>g</groupId><artifactId>p</artifactId><version>${v}</version></dependency>"
              "<dependency><groupId>org.clojure</groupId><artifactId>clojure</artifactId><version>1.12.0</version></dependency>"
              "<dependency><groupId>g</groupId><artifactId>r</artifactId><version>2</version><scope>runtime</scope></dependency>"
              "</dependencies></project>"))))
(assert= nil (clove/pom-parse-deps* "<project></project>"))
; end-to-end in a subprocess (so ./vendor of this repo stays untouched):
; file:// maven repo with a pom-transitive chain, a git dep carrying its own
; deps.edn, and a :local/root dep
(let [T (str (fs/temp-dir) "/clove-vendor-selftest")
      exe (str (clove/exe-dir*) "/clove")]
  (sh (str "rm -rf " (pr-str T)))
  (fs/create-dir (str T "/build/liba/liba"))
  (spit (str T "/build/liba/liba/core.clj")
        "(ns liba.core) (defn greet [n] (str \"hello \" n))")
  (fs/create-dir (str T "/build/liba/META-INF/maven/com.example/liba"))
  (spit (str T "/build/liba/META-INF/maven/com.example/liba/pom.xml")
        "<project><groupId>com.example</groupId><artifactId>liba</artifactId><version>1.0.0</version></project>")
  (fs/create-dir (str T "/build/libb/libb"))
  (spit (str T "/build/libb/libb/core.clj")
        "(ns libb.core (:require [liba.core :as a])) (defn shout [n] (str/upper-case (a/greet n)))")
  (fs/create-dir (str T "/build/libb/META-INF/maven/com.example/libb"))
  (spit (str T "/build/libb/META-INF/maven/com.example/libb/pom.xml")
        (str "<project><groupId>com.example</groupId><artifactId>libb</artifactId><version>2.0.0</version>"
             "<dependencies><dependency><groupId>com.example</groupId><artifactId>liba</artifactId><version>1.0.0</version></dependency>"
             "<dependency><groupId>org.clojure</groupId><artifactId>clojure</artifactId><version>1.12.0</version></dependency>"
             "</dependencies></project>"))
  (fs/create-dir (str T "/m2/com/example/liba/1.0.0"))
  (fs/create-dir (str T "/m2/com/example/libb/2.0.0"))
  (sh (str "cd " T "/build/liba && zip -qr " T "/m2/com/example/liba/1.0.0/liba-1.0.0.jar ."))
  (sh (str "cd " T "/build/libb && zip -qr " T "/m2/com/example/libb/2.0.0/libb-2.0.0.jar ."))
  (fs/create-dir (str T "/gitrepo/src/gitlib"))
  (spit (str T "/gitrepo/src/gitlib/core.clj")
        "(ns gitlib.core (:require [libb.core :as b])) (defn loud [n] (str (b/shout n) \"!\"))")
  (spit (str T "/gitrepo/deps.edn") "{:deps {com.example/libb {:mvn/version \"2.0.0\"}}}")
  (sh (str "cd " T "/gitrepo && git init -q && git add -A"
           " && git -c user.email=t@t -c user.name=t commit -qm x"))
  (let [sha (str/trim (:out (sh (str "cd " T "/gitrepo && git rev-parse HEAD"))))]
    (fs/create-dir (str T "/localproj/src/localx"))
    (spit (str T "/localproj/src/localx/core.clj") "(ns localx.core) (def answer 42)")
    (fs/create-dir (str T "/proj"))
    (spit (str T "/proj/deps.edn")
          (str "{:deps {io.example/gitlib {:git/url \"" T "/gitrepo\" :git/sha \"" sha "\"}"
               " local/x {:local/root \"../localproj\"}}}"))
    (spit (str T "/proj/run.clj")
          (str "(require 'fs) (require 'process)"
               "(reset! clove/vendor-repos* [[\"file://" T "/m2/\" \"local-m2\"]])"
               "(clove/vendor-deps! \"deps.edn\")"))
    (let [r (sh (str "cd " T "/proj && " exe " run.clj"))]
      (assert= 0 (:exit r))
      (assert= true (str/includes? (:out r) "(require 'gitlib.core)   ; loads OK"))
      (assert= true (str/includes? (:out r) "(require 'liba.core)   ; loads OK"))
      (assert= true (str/includes? (:out r) "(require 'libb.core)   ; loads OK"))
      (assert= true (str/includes? (:out r) "(require 'localx.core)   ; loads OK"))
      (assert= true (fs/exists? (str T "/proj/vendor/liba/core.clj")))
      (assert= true (fs/exists? (str T "/proj/vendor/gitlib/core.clj")))))
  (sh (str "rm -rf " (pr-str T))))
) ; end when clove-test-vendor?

; ── bundle --library: C-ABI shared library round-trip ──
; Compiles all of clove.c once (-O0 keeps it quick); unix-only, needs cc and
; the clove.c source in cwd. CLOVE_GC_STRESS is cleared for the subprocesses:
; the generated C is a megabyte-scale string and stress-GC'ing its assembly
; tests nothing this section is about.
(when (and clove-test-unix? (clove/slurp-maybe "clove.c"))
(require 'fs)
(let [T (str (fs/temp-dir) "/clove-libtest")
      exe (str (clove/exe-dir*) "/clove")]
  (sh (str "rm -rf " (pr-str T)))
  (fs/create-dir T)
  (spit (str T "/greet.clj") "(defn greet [n] (str \"hello, \" n \"!\"))")
  (spit (str T "/host.c")
        (str "#include <stdio.h>\n"
             "int clove_lib_init(void);\n"
             "const char *clove_lib_eval(const char *src);\n"
             "const char *clove_lib_last_error(void);\n"
             "int main(void) {\n"
             "  if (clove_lib_init() != 0) return 1;\n"
             "  printf(\"%s\\n\", clove_lib_eval(\"(greet \\\"lib\\\")\"));\n"
             "  const char *bad = clove_lib_eval(\"(nope)\");\n"
             "  printf(\"%s\\n\", bad ? \"BAD\" : \"got-error\");\n"
             "  printf(\"%s\\n\", clove_lib_eval(\"(+ 1 2)\"));\n"
             "  return 0;\n}\n"))
  (let [rb (sh (str "env -u CLOVE_GC_STRESS " exe " bundle --library --cflags=-O0 "
                    T "/greet.clj " T "/libgreet.so"))]
    (assert= 0 (:exit rb))
    (assert= true (fs/exists? (str T "/libgreet.so.h")))
    (let [rc (sh (str "cd " T " && cc -O0 host.c ./libgreet.so -o host 2>&1"))]
      (assert= 0 (:exit rc))
      ; subshell: clove's sh appends 2>&1, which would override a bare
      ; 2>/dev/null and pull the expected eval-error print into :out
      (let [r (sh (str "(cd " T " && LD_LIBRARY_PATH=. ./host 2>/dev/null)"))]
        (assert= 0 (:exit r))
        (assert= "\"hello, lib!\"\ngot-error\n3\n" (:out r)))))
  (sh (str "rm -rf " (pr-str T)))))

; ── library survey: upstream clojure.set via loading require ──
(require '[clojure.set :refer [union intersection difference rename-keys map-invert project join select subset?]])
(assert= #{1 2 3} (union #{1 2} #{2 3}))
(assert= #{2 3} (intersection #{1 2 3} #{2 3 4}))
(assert= #{1 3} (difference #{1 2 3} #{2}))
(assert= {:x 1 :b 2} (rename-keys {:a 1 :b 2} {:a :x}))
(assert= {1 :a 2 :b} (map-invert {:a 1 :b 2}))
(assert= #{{:a 1} {:a 3}} (project #{{:a 1 :b 2} {:a 3 :b 4}} [:a]))
(assert= #{{:id 1 :name :ann :age 30}}
         (join #{{:id 1 :name :ann}} #{{:id 1 :age 30}}))
(assert= #{1 3 5} (select odd? #{1 2 3 4 5}))
(assert= true (subset? #{1} #{1 2}))
(require 'clojure.set)                               ; idempotent reload
(assert= #{1 2} (union #{1} #{2}))
(assert= true (identical? :a :a))
(assert= false (identical? [1] [1]))
(assert= {:a 1} (persistent! (assoc! (transient {}) :a 1)))   ; map shim
(assert= #{:x} (persistent! (conj! (transient #{}) :x)))      ; set shim

; ── library survey round 2: medley + clojure.walk + enabling compat ──
(assert= [1 2 3 4] [1 #?@(:clove [2 3]) 4])          ; #?@ splicing
(assert= [1 2] [1 #_(ignored junk) 2])               ; #_ discard
(def coll' [1 2])                                    ; apostrophe in symbols
(assert= 2 (count coll'))
(assert= 120 ((fn fact [n] (if (zero? n) 1 (* n (fact (dec n))))) 5))  ; named fn
(assert= :early (reduce (fn [a x] (if (> a 10) (reduced :early) (+ a x))) 0 (range 100)))
(assert= 6 (unreduced (reduce + [1 2 3])))
(assert= {:a 1 :b 2} (conj {:a 1} [:b 2]))           ; entries conj onto maps
(assert= {:a 1 :b 2} (conj {:a 1} {:b 2}))
(assert= true (coll? [1]))
(assert= false (coll? "s"))
(require '[medley.core :as m])
(assert= {:a 1 :c 3} (m/assoc-some {:a 1} :b nil :c 3))
(assert= 4 (m/find-first even? [1 3 4 5]))
(assert= {:a {:x 1 :y 2}} (m/deep-merge {:a {:x 1}} {:a {:y 2}}))
(assert= {:a 1} (m/remove-vals nil? {:a 1 :b nil}))
(assert= (list 1 :a 2 :b 3) (m/interleave-all [1 2 3] [:a :b]))
(assert= {:b 3 :a 2} (m/map-vals inc {:a 1 :b 2}))
(require '[clojure.walk :refer [postwalk keywordize-keys prewalk-replace]])
(assert= {:a 2 :b [3 4]} (postwalk (fn [x] (if (int? x) (inc x) x)) {:a 1 :b [2 3]}))
(assert= {:a 1 :b {:c 2}} (keywordize-keys {"a" 1 "b" {"c" 2}}))
(assert= [:y [:y :z]] (prewalk-replace {:x :y} [:x [:x :z]]))

; ── metadata + clojure.zip (the structural unlock) ──
(assert= {:k :v} (meta (with-meta [1] {:k :v})))
(assert= nil (meta [1]))
(assert= [1] (with-meta [1] {:k :v}))                ; meta invisible to =
(assert= {:a 1 :b 2} (meta (vary-meta (with-meta [] {:a 1}) assoc :b 2)))
(assert= 42 (with-meta 42 {}))   ; lenient: metadata on an immutable scalar is ignored, not an error
(require '[clojure.zip :as z])
(def zt (z/vector-zip [1 [2 3] 4]))
(assert= 3 (-> zt z/down z/right z/down z/right z/node))
(assert= [2 [2 3] 4] (z/root (z/edit (-> zt z/down) inc)))
(assert= [:X [2 3] 4] (-> zt z/down (z/replace :X) z/root))
(assert= [1 [3] 4] (-> zt z/down z/right z/down z/remove z/root))

; ── metadata propagation through collection ops ──
(assert= {:m 1} (meta (conj (with-meta [] {:m 1}) 2)))
(assert= {:m 2} (meta (assoc (with-meta {} {:m 2}) :k :v)))
(assert= {:m 3} (meta (dissoc (assoc (with-meta {} {:m 3}) :k 1) :k)))
(assert= {:m 4} (meta (conj (with-meta #{} {:m 4}) :x)))
(assert= {:m 5} (meta (conj (with-meta (list 1) {:m 5}) 0)))
(assert= {:m 6} (meta (assoc (with-meta [1 2] {:m 6}) 0 :x)))
(assert= {:m 7} (meta (into (with-meta [] {:m 7}) [1 2 3])))  ; transient roundtrip
(assert= {:m 8} (meta (update (with-meta {:n 1} {:m 8}) :n inc)))
(assert= nil (meta (conj [] 1)))                     ; no meta, no cost
; ── reify over the type/multimethod machinery ──
(defprotocol RTest (r-go [x]))
(def r-obj (reify RTest (r-go [_] :reified)))
(assert= :reified (r-go r-obj))
(assert= [1 2] (subvec [0 1 2 3] 1 3))
(assert= "\f" (str \formfeed))
(assert= 11 (int \o013))

; ── lazy-tail truncation bug (the reify reproducer, now fixed) ──
(defmacro lt-do [& forms]
  (cons 'do (concat (list (first forms)) (rest forms))))   ; lazy-tailed expansion
(def lt-probe (atom []))
(lt-do (swap! lt-probe conj 1) (swap! lt-probe conj 2) (swap! lt-probe conj 3))
(assert= [1 2 3] @lt-probe)                                ; was [] — silent truncation
(defmacro lt-reify [& clauses]                             ; the original lazy reify shape
  (let [t (keyword (str (gensym)))
        impls (filter list? clauses)]
    `(do ~@(map (fn [[m params & body]]
                  `(defmethod ~m ~t ~(vec params) ~@body))
                impls)
         {:clove/type ~t})))
(defprotocol LTP (lt-go [x]) (lt-go2 [x]))
(def lt-obj (lt-reify LTP (lt-go [_] :a) (lt-go2 [_] :b)))
(assert= :a (lt-go lt-obj))
(assert= :b (lt-go2 lt-obj))
(assert= 6 (eval (cons '+ (map inc [0 1 2]))))             ; lazy call form

; ── transducers ──
(assert= 30 (transduce (comp (map-xf inc) (filter-xf even?)) + 0 (range 10)))
(assert= [0 1 2] (transduce (take-xf 3) conj (range)))      ; infinite + early exit
(assert= (list 0 1 4 9) (sequence*2 (comp (map-xf (fn [x] (* x x))) (take-xf 4)) (range)))
(assert= (list 1 2 3) (eduction (map-xf inc) (take-xf 3) (range)))
(assert= [1 3] (transduce (keep-xf (fn [x] (when (odd? x) x))) conj [1 2 3 4]))
(assert= [0 0 1 1] (transduce (comp (mapcat-xf (fn [x] [x x])) (take-xf 4)) conj (range)))
(assert= [1 2 3] (transduce (distinct-xf) conj [1 1 2 3 2]))
(assert= [] (conj))                                          ; (conj) => []
(assert= [3 4] (reduce (fn [a x] (if (> x 4) (reduced a) (conj a x))) [3] [4 5 6]))
(assert= :inf (reduce (fn [a x] (if (> x 100) (reduced :inf) a)) nil (range)))  ; lazy reduce

; ── cheap tier ──
(assert= (list 1 2 3 1) (dedupe [1 1 2 2 3 1]))
(assert= (list (list 1 1) (list 2 4) (list 5)) (partition-by even? [1 1 2 4 5]))
(assert= [(list 0 1 2) (list 3 4 5)] (split-with (fn [x] (< x 3)) (range 6)))
(assert= 5 (count (tree-seq list? seq (list 1 (list 2 3)))))
(assert= (list 1 2) (take 2 (lazy-cat [1] [2 3])))
(assert= true (not-any? even? [1 3]))
(assert= true (not-every? even? [2 3]))
(assert= {:a [1 2]} (edn/read-string "{:a [1 2]}"))

; ── fs.clj / process.clj batteries ──
(when clove-test-unix?  ; process tests use POSIX tools
(load-file "fs.clj")
(load-file "process.clj")
(assert= true (fs/exists? "clove.c"))
(assert= true (fs/directory? "vendor"))
(assert= false (fs/directory? "clove.c"))
(assert= true (contains? (set (fs/list-dir "vendor")) "clojure"))
(assert= "c.clj" (fs/file-name "/a/b/c.clj"))
(assert= "/a/b" (fs/parent "/a/b/c.clj"))
(assert= "gz" (fs/extension "x.tar.gz"))
(fs/create-dir "/tmp/clove-fs-suite")
(assert= true (fs/directory? "/tmp/clove-fs-suite"))
(fs/delete "/tmp/clove-fs-suite")
(assert= false (fs/exists? "/tmp/clove-fs-suite"))
(assert= "hello world's" (process/out "echo" "hello world's"))
(assert= 0 (:exit (process/sh "true")))
(assert= :threw (try (process/shell "false") (catch Exception e :threw)))
;; regression: under (require 'process) the ns-local resolution used to make
;; process/sh's internal bare `sh` mean ITSELF — an infinite tail-call loop
(require 'process)
(assert= 0 (:exit (process/sh "true")))
;; regression: mkdir-p creates PARENTS (it was a bare one-level mkdir)
(assert= true (fs/create-dir "/tmp/clove-fs-suite/deep/nested"))
(assert= true (fs/directory? "/tmp/clove-fs-suite/deep/nested"))
(sh "rm -rf /tmp/clove-fs-suite")
) ; end when-unix

; str/index-of
(assert= 6 (str/index-of "hello world" "world"))
(assert= 2 (str/index-of "ababab" "ab" 1))
(assert= nil (str/index-of "abc" "zz"))
(assert= 0 (str/index-of "abc" "abc"))

; with-out-str
(assert= "hi42" (with-out-str (print "hi") (print 42)))
(assert= "" (with-out-str))
(assert= :threw (try (with-out-str (throw (ex-info "x" {}))) (catch Exception e :threw)))
(assert= "restored" (do (try (with-out-str (throw (ex-info "x" {}))) (catch Exception e nil))
                        (with-out-str (print "restored"))))
(assert= "ab" (with-out-str (print "a") (with-out-str (print "hidden")) (print "b")))

; clove/mtime* — milliseconds since epoch, nil when missing
(assert= true (> (clove/mtime* "tests.clj") 1500000000000))
(assert= nil (clove/mtime* "/no/such/file/anywhere"))

; tcp primitives — listen + accept timeout + close (loopback)
(assert= true (let [srv (tcp/listen 17893)]
                (let [r (tcp/accept srv 10)]   ; no client: times out → nil
                  (tcp/close srv)
                  (nil? r))))

; clerk notebook battery
(load-file "clerk.clj")
(assert= [{:kind :md :text "# Title"}
          {:kind :code :text "(+ 1 2)" :dirs {}}]
         (clerk/parse ";; # Title\n\n(+ 1 2)\n"))
(assert= 2 (count (clerk/parse "(defn f [x]\n  (* x 2))\n\n(f 21)\n")))
(assert= :code (:kind (first (clerk/parse "(def s \";; not prose\")\n"))))
(assert= 1 (count (clerk/parse "(def a\n  1)\n")))           ; multiline form = one cell
(assert= {"hide-code" true} (:dirs (second (clerk/parse ";; intro\n;; @clerk:hide-code\n(+ 1 1)\n"))))
; percent cells (opt-in by any ;; %% line): a cell is the run of code between
; boundaries (;; %%, prose, directives); blank lines and ; comments stay inside
(assert= ["(def a 1)\n\n; note\n(+ a 1)" "(g 5)\n(g 6)" "(+ 1 1)"]
         (mapv :text (filter #(= :code (:kind %))
                             (clerk/parse ";; %%\n(def a 1)\n\n; note\n(+ a 1)\n;; %% two\n(g 5)\n(g 6)\n;; prose\n(+ 1 1)\n"))))
(assert= [{:kind :code :text "(def a 1)\n(inc a)" :dirs {"hide-code" true}} {:kind :code :text "(+ 1 1)" :dirs {}}]
         (clerk/parse ";; %%\n;; @clerk:hide-code\n(def a 1)\n(inc a)\n;; %%\n(+ 1 1)\n"))
(assert= 2 (count (clerk/parse "(def s \";; %% not a marker\")\n(+ 1 1)\n")))  ; no marker: per-form
(assert= {:value 3 :error nil :out ""} (clerk/eval-cell "(+ 1 2)"))
(assert= {:value 2 :error nil :out "side"} (clerk/eval-cell "(print \"side\") (+ 1 1)"))
(assert= true (string? (:error (clerk/eval-cell "(/ 1 0)"))))
(assert= 42 (do (clerk/eval-cell "(def clerk-test-x 42)") clerk-test-x))  ; defs persist
(assert= "&lt;a&gt; &amp; b" (clerk/escape "<a> & b"))
(assert= "<h1>Hi</h1>" (clerk/md->html "# Hi"))
(assert= "<p>a <strong>b</strong> <em>c</em> <code>d</code></p>" (clerk/md->html "a **b** *c* `d`"))
(assert= "<p><a href=\"http://x.y\">go</a></p>" (clerk/md->html "[go](http://x.y)"))
(assert= "<ul><li>one</li><li>two</li></ul>" (clerk/md->html "- one\n- two"))
(assert= "<ol><li>a</li><li>b</li></ol>" (clerk/md->html "1. a\n2. b"))
(assert= "<p>x</p><p>y</p>" (clerk/md->html "x\n\ny"))
(assert= "<p>math $e^x$ stays</p>" (clerk/md->html "math $e^x$ stays"))
; a wrapped list item continues the item; fenced code (C escaped, Clojure
; highlighted); quotes; all used by doc/ pages
(assert= "<ul><li>long item that wraps</li><li>b</li></ul><p>p</p>" (clerk/md->html "- long item\n  that wraps\n- b\n\np"))
(assert= "<pre class=\"src\">int x = a &lt; b;</pre>" (clerk/md->html "```c\nint x = a < b;\n```"))
(assert= true (str/includes? (clerk/md->html "```\n(inc 1)\n```") "<span class=\"pun\">(</span>"))
;; tables: a |---| row marks a header; an all-empty header is dropped
(assert= "<table><thead><tr><th>a</th><th><code>b</code></th></tr></thead><tbody><tr><td>1</td><td></td></tr></tbody></table>"
         (clerk/md->html "| a | `b` |\n|---|---|\n| 1 | |"))
(assert= "<p>x</p><table><tbody><tr><td>k</td><td>v</td></tr></tbody></table>"
         (clerk/md->html "x\n\n| | |\n|---|---|\n| k | v |"))
(assert= "<blockquote><p>q <em>r</em> s</p></blockquote><p>t</p>" (clerk/md->html "> q *r*\n> s\n\nt"))
;; every name on the docs site's cheat sheet exists here and has a docstring
(when-let [cs (clove/slurp-maybe "doc/cheatsheet.edn")]
  (clove/ensure-docs!)
  (require '[clojure.set :as set] 'clojure.walk 'clojure.data
           '[clojure.core.async :as async] '[clojure.data.priority-map :refer [priority-map]])
  (assert= [] (vec (for [[_ & boxes] (read-string cs), [_ & rows] boxes, [_ & names] rows, n names
                         :when (and (symbol? n) (nil? (:doc (clove/doc-info* n))))]
                     n))))
; notebook css inlines brand/palette.css's tokens verbatim, in order
(when-let [pal (clove/slurp-maybe "brand/palette.css")]
  (assert= (re-seq #"--[a-z-]+: +[^;]+;" pal) (re-seq #"--[a-z-]+: +[^;]+;" clove/clerk-css)))
(assert= true (str/includes? (clerk/hl "(def x \"s\")") "<span class=\"str\">\"s\"</span>"))
(assert= true (str/includes? (clerk/hl "; note") "class=\"com\""))
(assert= true (str/includes? (clerk/hl ":kw") "class=\"kwd\""))
(assert= true (str/includes? (clerk/render-value {:a 1}) "<table>"))
(assert= true (str/includes? (clerk/render-value [{:a 1} {:a 2}]) "<th>"))
(assert= "<div class=\"raw\"><b>x</b></div>" (clerk/render-value "<b>x</b>"))
(assert= true (str/includes? (clerk/render-value [1 2 3]) "class=\"value\""))
(when clove-test-unix?  ; notebook render tests write under /tmp
; incremental render cache: re-render evaluates only changed cells + dependents
(def clerk-log (atom []))
(spit "/tmp/clove-nb.clj"
      ";; # t\n(def na 1)\n(def nb (do (swap! clerk-log conj :b) (* na 10)))\n(def nc (do (swap! clerk-log conj :c) 9))\n")
(clerk/render-file "/tmp/clove-nb.clj" false)
(assert= [:b :c] @clerk-log)                          ; first render: both cells run
(reset! clerk-log [])
(clerk/render-file "/tmp/clove-nb.clj" false)
(assert= [] @clerk-log)                               ; unchanged: nothing re-runs
(spit "/tmp/clove-nb.clj"
      ";; # t\n(def na 2)\n(def nb (do (swap! clerk-log conj :b) (* na 10)))\n(def nc (do (swap! clerk-log conj :c) 9))\n")
(reset! clerk-log [])
(clerk/render-file "/tmp/clove-nb.clj" false)
(assert= [:b] @clerk-log)                             ; edit na: only dependent nb re-runs
(sh "rm -f /tmp/clove-nb.clj")
; redefinition ordering across renders: a later cell's redef wins; editing the
; earlier def keeps the later one winning; removing the redef falls back
(spit "/tmp/clove-nb.clj" ";; #\n(defn rf [] 1)\n(defn rf [] 2)\n(def rres (rf))\n")
(clerk/render-file "/tmp/clove-nb.clj" false)
(assert= 2 rres)                                      ; B's redef wins
(spit "/tmp/clove-nb.clj" ";; #\n(defn rf [] 5)\n(defn rf [] 2)\n(def rres (rf))\n")
(clerk/render-file "/tmp/clove-nb.clj" false)
(assert= 2 rres)                                      ; edit A: B's redef still wins (not 5)
(spit "/tmp/clove-nb.clj" ";; #\n(defn rf [] 5)\n(def junk 7)\n(def rres (rf))\n")
(clerk/render-file "/tmp/clove-nb.clj" false)
(assert= 5 rres)                                      ; remove B's redef: falls back to A
(sh "rm -f /tmp/clove-nb.clj")
; judge tests in a notebook show a verdict; without judge, test is just test
(spit "/tmp/clove-nb.clj" "(ns nbj (:refer-clojure :exclude [test]) (:require [judge :refer [test test-error trust]]))\n(defn jf [x] (* 2 x))\n(test (jf 3) 6)\n(test (jf 3) 7)\n(test (jf 3))\n(test (map jf [1 2]) '(2 4))\n(test-error (throw (ex-info \"boom\" {})) \"boom\")\n(test-error 3 \"boom\")\n(trust (throw (ex-info \"re-run\" {})) 1)\n(test (no-such-fn 1) 1)\n")
(let [verdicts (fn [] (mapv second (re-seq #"<pre class=\"judge ([a-z]+)\">" (clerk/render-file "/tmp/clove-nb.clj" false))))
      h (clerk/render-file "/tmp/clove-nb.clj" false)]
  (assert= ["pass" "fail" "new" "pass" "pass" "error" "pass" "error"] (verdicts))
  (assert= true (str/includes? h "<span class=\"mark\">✗</span> got      6\n  expected 7"))
  (assert= true (str/includes? h "<span class=\"mark\">✓</span> '(2 4)"))
  ; a cached verdict follows its dependencies
  (spit "/tmp/clove-nb.clj" (str/replace (slurp "/tmp/clove-nb.clj") "(* 2 x)" "(inc (* 2 x))"))
  (assert= ["fail" "pass" "new"] (vec (take 3 (verdicts)))))
(in-ns 'user)
(sh "rm -f /tmp/clove-nb.clj")
(clerk/eval-cell "(ns nbmine (:refer-clojure :exclude [test]))")
(clerk/eval-cell "(defn test [a] [a :x])")
(assert= {:value [1 :x] :error nil :out ""} (clerk/eval-cell "(test 1)"))
(assert= true (string? (:error (clerk/eval-cell "(+ 1 2))"))))   ; stray closer is not dropped
; judge reports errors with a line, and never passes a file it couldn't finish
(let [run (fn [src] (spit "/tmp/clove-judge-err.clj" (str "(require '[judge :refer [test test-error]])\n" src))
            (let [r (sh "./clove judge /tmp/clove-judge-err.clj")] [(:exit r) (:out r)]))
      has? (fn [[exit out] code text] (and (= exit code) (str/includes? out text)))]
  (assert= true (has? (run "(nope 1)\n") 2 "clj:2 error: "))
  (assert= true (has? (run "(test 1 1)\n(defn g [x]\n  x\n") 2 "clj:3 error: the form starting here is never closed"))
  (assert= true (has? (run "(test 1 1))\n") 2 "clj:2 error: unmatched )"))
  (assert= true (has? (run "(test (str \"abc) 2)\n") 2 "unterminated string"))
  (assert= true (has? (run "(test-error 3 \"x\")\n") 1 "0 passed, 1 failed"))
  (assert= true (has? (run "(test (/ 1 0) 1)\n(test 2 2)\n") 1 "clj:2 test: threw "))
  (assert= true (has? (run "(test (/ 1 0) 1)\n(test 2 2)\n") 1 "1 passed, 1 failed"))
  (assert= true (has? (run "(test (str \\( \\\") \"(\\\"\")\n") 0 "1 test passed")))
(sh "rm -f /tmp/clove-judge-err.clj /tmp/clove-judge-err.clj.tested")
(in-ns 'user)
(assert= nil (:tests (clerk/eval-cell "(+ 1 2)")))
; percent cell renders only its last value; a trailing nil suppresses output
(spit "/tmp/clove-nb.clj" ";; %%\n(def pa 1)\n(+ pa 100)\n;; %%\n(+ pa 200)\nnil\n")
(let [h (clerk/render-file "/tmp/clove-nb.clj" false)]
  (assert= ["101"] (mapv second (re-seq #"<pre class=\"value\">([^<]*)</pre>" h))))
(sh "rm -f /tmp/clove-nb.clj")
; standalone pages (-S): flags in any order; cells carry their source for the
; in-browser interpreter; --wasm-url references a hosted interpreter (no emcc)
(assert= {:file "nb.clj" :out "o.html" :standalone true :wasm-url "u.js"}
         (clerk/parse-args ["-S" "nb.clj" "--wasm-url" "u.js" "-o" "o.html"]))
(assert= {:file "nb" :port "9000"} (clerk/parse-args ["nb" "9000"]))
(spit "/tmp/clove-nb.clj" ";; %%\n(def sa 1)\n(+ sa \"<x>\")\n")
(let [h (clerk/render-file "/tmp/clove-nb.clj" false {:standalone true :wasm-url "https://x.test/c.js"})]
  (assert= true (str/includes? h "<textarea class=\"clerk-t\" hidden>\n(def sa 1)\n(+ sa \"&lt;x&gt;\")</textarea>"))
  (assert= true (str/includes? h "<script src=\"https://x.test/c.js\"></script>"))
  (assert= true (str/includes? h "<textarea id=\"clerk-lib\" hidden>"))
  (assert= false (str/includes? (clerk/render-file "/tmp/clove-nb.clj" false) "clerk-live")))
(assert= true (str/includes? (clerk/wasm-cell "(+ 1 2)" {}) "<pre class=\"value\">3</pre>"))
; the full inlined build, only where emscripten is installed (cached per clove.c)
(when (zero? (:exit (sh "command -v emcc >/dev/null")))
  (let [h (clerk/render-file "/tmp/clove-nb.clj" false {:standalone true})]
    (assert= true (str/includes? h "CloveWasm"))
    ; the inlined interpreter must not close its own <script> early
    (assert= (count (re-seq #"<script" h)) (count (re-seq #"</script>" h)))))
(sh "rm -f /tmp/clove-nb.clj")
) ; end when-unix

; defonce
(defonce clove-defonce-probe (atom 0))
(swap! clove-defonce-probe inc)
(defonce clove-defonce-probe (atom 0))
(assert= 1 @clove-defonce-probe)

; dir natives + clerk directory walking
(assert= true (clove/dir?* "vendor"))
(assert= false (clove/dir?* "clove.c"))
(assert= false (clove/dir?* "/no/such/dir"))
(assert= true (vector? (clove/list-dir* "vendor")))
(assert= nil (clove/list-dir* "/no/such/dir"))
(when clove-test-unix?  ; clerk dir walking builds a /tmp tree via fs.clj
(fs/create-dir "/tmp/clove-clerk-walk")
(fs/create-dir "/tmp/clove-clerk-walk/sub")
(fs/create-dir "/tmp/clove-clerk-walk/.git")
(spit "/tmp/clove-clerk-walk/a.clj" "(+ 1 1)")
(spit "/tmp/clove-clerk-walk/sub/b.clj" "(+ 2 2)")
(spit "/tmp/clove-clerk-walk/.git/c.clj" "(+ 3 3)")
(spit "/tmp/clove-clerk-walk/notes.txt" "hi")
(assert= #{"/tmp/clove-clerk-walk/a.clj" "/tmp/clove-clerk-walk/sub/b.clj"}
         (set (clove/clerk-walk "/tmp/clove-clerk-walk")))
(assert= "/tmp/clove-clerk-walk/sub/b.clj"
         (clove/clerk-changed (dissoc (clove/clerk-snapshot "/tmp/clove-clerk-walk")
                                     "/tmp/clove-clerk-walk/sub/b.clj")
                             (clove/clerk-snapshot "/tmp/clove-clerk-walk")))
(assert= nil (let [s (clove/clerk-snapshot "/tmp/clove-clerk-walk")] (clove/clerk-changed s s)))
(sh "rm -rf /tmp/clove-clerk-walk")
) ; end when-unix

; transducer arities — (map f) etc. are transducers
(assert= [1 3 5 7 9] (into [] (comp (map inc) (filter odd?)) (range 10)))
(assert= [0 2 4 6] (into [] (remove odd?) (range 8)))
(assert= '([0 0] [1 1] [2 2]) (sequence (comp (take 3) (map-indexed vector)) (range)))
(assert= [1 2 3 4] (transduce (comp cat (distinct)) conj [[1 2] [2 3] [3 4]]))
(assert= [[0 1 2] [3 4 5] [6 7]] (into [] (partition-all 3) (range 8)))
(assert= [[1 1] [2 4] [5]] (into [] (partition-by odd?) [1 1 2 4 5]))
(assert= [1 :sep 2 :sep 3] (into [] (interpose :sep) [1 2 3]))
(assert= [1 2 3 1] (into [] (dedupe) [1 1 2 2 3 1]))
(assert= [0 1 2] (into [] (comp (drop-while neg?) (take-while (fn [x] (< x 3)))) [-2 -1 0 1 2 3 4]))
(assert= [:b :d] (into [] (keep-indexed (fn [i x] (when (odd? i) x))) [:a :b :c :d]))
(assert= [2 3] (into [] (comp (drop 1) (take 2)) [1 2 3 4]))
(assert= '(3 4 1 2) (into () (mapcat reverse) [[1 2] [3 4]]))
(assert= [:x] (into [] (keep (fn [v] (when (= v 1) :x))) [0 1 2]))
(assert= 3 (transduce (map identity) (completing conj count) [] [9 9 9]))
(assert= 26 (transduce (comp (map rest)
                             (map (fn [v] (map parse-long v)))
                             (map (partial apply *)))
                       + (re-seq #"mul\((\d+),(\d+)\)" "xmul(2,3)ymul(4,5)z")))
(assert= 3 (transduce (take 3) + (range)))          ; early termination
(assert= [1 2] (sequence (map identity) [1 2]))
(assert= [9 1 2] (into [9] (map inc) [0 1]))
; 2-arity (and seq) forms unchanged by the redefinition
(assert= '(2 3) (map inc [1 2]))
(assert= '(11 22) (map + [1 2] [10 20]))
(assert= '(1 3) (filter odd? [1 2 3]))
(assert= '(0 1 2) (take 3 (range)))
(assert= '(2 3) (drop 1 [1 2 3]))
(assert= '(1 2) (distinct [1 1 2]))
(assert= '((1 2) (3)) (partition-all 2 [1 2 3]))

; case — list branches match members; no match without default throws
(assert= :slide (case \> (\> \<) :slide :other))
(assert= :other (case \^ (\> \<) :slide :other))
(assert= :mid (case 5 (1 2 3) :low (4 5 6) :mid :high))
(assert= :threw (try (case :zz :a 1) (catch Exception e :threw)))
(assert= :dflt (case :zz :a 1 :dflt))

; bit ops
(assert= 7 (bit-or 1 2 4))
(assert= 2 (bit-and 6 3))
(assert= 6 (bit-xor 5 3))
(assert= -1 (bit-not 0))
(assert= 1024 (bit-shift-left 1 10))
(assert= -4 (bit-shift-right -16 2))
(assert= 15 (unsigned-bit-shift-right -1 60))
(assert= true (bit-test 5 2))
(assert= 8 (bit-set 0 3))
(assert= 14 (bit-clear 15 0))
(assert= 4 (bit-and-not 5 1))

; missing-builtins batch
(assert= \a (char 97))
(assert= \a (char "a"))
(assert= '(1 3 6) (reductions + [1 2 3]))
(assert= '(10 11 13) (reductions + 10 [1 2]))
(assert= true ((every-pred pos? odd?) 3 5))
(assert= false ((every-pred pos? odd?) 3 4))
(assert= true ((some-fn neg? odd?) 2 3))
(assert= false ((some-fn neg? odd?) 2 4))   ; some-fn returns logical false, not nil
(assert= 3 ((memoize +) 1 2))
(assert= '(3 4) (take-last 2 [1 2 3 4]))
(assert= '(1 2) (drop-last [1 2 3]))
(assert= '(1) (drop-last 2 [1 2 3]))
(assert= '(0 3 6 9) (take-nth 3 (range 10)))
(assert= [0 2 4] (into [] (take-nth 2) (range 6)))
(assert= {"a" 1} (update-keys {:a 1} name))
(assert= {:a 2} (update-vals {:a 1} inc))
(assert= "a-bXc" (str/replace-first "aXbXc" "X" "-"))
(assert= "aXbXc" (str/replace-first "aXbXc" "Z" "-"))
(assert= "aa" (re-find (re-pattern "a+") "caat"))
(assert= :int (class 1))
(assert= true (boolean? false))
(assert= false (boolean? nil))
(assert= true (nat-int? 0))
(assert= false (nat-int? -1))
(assert= true (sequential? [1]))
(assert= false (sequential? {:a 1}))

; cons onto lazy-seq: print/equality/nth/count see through lazy tails
(assert= "(10 11 13)" (pr-str (cons 10 (lazy-seq (list 11 13)))))
(assert= true (= (cons 1 (lazy-seq (list 2))) (list 1 2)))
(assert= 6 (nth (map inc (range)) 5))
(assert= 2 (nth (cons 0 (lazy-seq (list 1 2))) 2))
(assert= 3 (count (cons 0 (lazy-seq (list 1 2)))))

; clojure.test + clojure.string shims; ns with [:require ...] vectors
(ns clove-test-shim-probe [:require [clojure.test :as ctest]
                          [clojure.string :as string]])
(ctest/deftest clove-shim-works (ctest/is (= 4 (+ 2 2))) (ctest/are [x y] (= x y) 1 1 2 2))
(assert= true (fn? ctest/run-tests))
(assert= ["a" "b"] (string/split "a b" #" "))
(assert= "HI" (clojure.string/upper-case "hi"))

; regex-aware str/split (regex literals carry :regex meta; strings stay literal)
(assert= ["a" "b"] (str/split "a\n\nb" #"\n\n"))
(assert= ["x" "y" "z"] (str/split "x1y22z" #"\d+"))
(assert= ["10" "5" "5"] (str/split "10R5L5" #"R|L"))
(assert= ["a" "b"] (str/split "a.b" "."))          ; literal: dot not regex
(assert= ["a" "b"] (str/split "a b" (re-pattern " ")))
(assert= {:regex true} (meta #"x+"))
(assert= "tagged" (with-meta "tagged" {:m 1}))     ; strings can carry meta now
(assert= {:m 1} (meta (with-meta "s" {:m 1})))

; def with meta on the name; ## literals; assert with message
(def ^:dynamic clove-dyn-probe 7)
(assert= 7 clove-dyn-probe)
(assert= true (< 1e300 ##Inf))
(assert= true (> -1e300 ##-Inf))
(assert= false (= ##NaN ##NaN))
(assert= :threw (try (assert false "context here") (catch AssertionError e :threw)))
(assert= nil (assert true "fine"))

; time / == / distinct? / deftype-stub / queue / priority peek-pop on maps
(assert= 7 (let [v (time (+ 3 4))] v))
(assert= true (== 1 1.0))
(assert= true (distinct? 1 2 3))
(assert= false (distinct? 1 1))
(deftype CloveProbeT [a b])                            ; plain (immutable) deftype
(assert= [1 2 :CloveProbeT] [(:a (CloveProbeT. 1 2)) (:b (CloveProbeT. 1 2)) (type (CloveProbeT. 1 2))])
(assert= [] clojure.lang.PersistentQueue/EMPTY)
(assert= [:b 2] (peek {:a 5 :b 2 :c 9}))
(assert= {:a 5} (pop {:a 5 :b 2}))
(assert= 3 (peek [1 2 3]))            ; vector peek unchanged
(assert= [1 2] (pop [1 2 3]))
(assert= 1 (peek (list 1 2)))

; vendor shims: priority-map, json, combinatorics
(require '[clojure.data.priority-map :refer [priority-map]])
(assert= [:y 1] (peek (assoc (priority-map :x 4) :y 1)))
(require '[clojure.math.combinatorics :as combo])
(assert= '([1 2] [1 3] [2 3]) (combo/combinations [1 2 3] 2))
(assert= 6 (count (combo/permutations [1 2 3])))
(assert= 8 (count (combo/subsets [1 2 3])))
(assert= '((1 :a) (1 :b) (2 :a) (2 :b)) (combo/cartesian-product [1 2] [:a :b]))
(require '[clojure.data.json :as cjson])
(assert= {:a 1} (cjson/read-str "{\"a\": 1}" :key-fn keyword))
(assert= "{\"a\":1}" (cjson/write-str {:a 1}))

; batch 4: flatten over lazy, top-level #_, mapv multi-coll, aliases, re-matches backtracking
(assert= '(1 2 3 1 2 3) (flatten (repeat 2 (concat [1 2] [3]))))
(assert= '(1 2 3 4) (flatten [[1 [2 3]] 4]))
#_(this form is discarded entirely at top level)
(assert= [2 4 6] (mapv * (repeat 3 2) [1 2 3]))
(assert= 12 (*' 3 4))
(assert= 5 (+' 2 3))
(assert= true (char? \a))
(assert= false (char? "ab"))
(assert= false (char? 7))
(assert= "xy" (re-matches #"x|xy" "xy"))           ; backtracks into alternation
(assert= ["steps" "steps"] (re-matches #"(step|steps)" "steps"))
(assert= ["rotate left 6 steps" "left" "6" "steps"]
         (re-matches #"rotate (left|right) (\d+) (step|steps)" "rotate left 6 steps"))
(assert= nil (re-matches #"a+" "aab"))
(assert= ["aab" "aa" "b"] (re-matches #"(a*)(b)" "aab"))
(assert= "x" (re-find #"x|xy" "xy"))               ; re-find stays unanchored

; md5 native + the canonical Java digest idiom verbatim
(assert= "d41d8cd98f00b204e9800998ecf8427e" (clove/md5* ""))
(assert= "900150983cd24fb0d6963f7d28e17f72" (clove/md5* "abc"))
(assert= "9e107d9d372bb6826bd81d3542a419d6" (clove/md5* "The quick brown fox jumps over the lazy dog"))
(defn clove-test-md5 [s]
  (let [algorithm (MessageDigest/getInstance "MD5")
        raw (.digest algorithm (.getBytes s))]
    (format "%032x" (BigInteger. 1 raw))))
(assert= "000001dbbfa3a5c83a2d506429c7b00e" (clove-test-md5 "abcdef609043"))

; interop shims
(assert= 2 (.indexOf "hello" "llo"))
(assert= -1 (.indexOf "hello" "z"))
(assert= 2 (.indexOf [4 5 6] 6))
(assert= -1 (.indexOf [1] 9))
(assert= 5 (Integer/parseInt "101" 2))
(assert= 42 (Integer/parseInt "42"))
(assert= 15 (Character/digit \f 16))
(assert= -1 (Character/digit \z 10))
(assert= 2.0 (Math/sqrt 4))
(assert= :threw (try (throw (AssertionError. "boom")) (catch AssertionError e :threw)))

; variadic map (transpose idiom) + regex lookahead
(assert= '((1 3 5) (2 4 6)) (apply map list [[1 2] [3 4] [5 6]]))
(assert= '(9 18) (apply map - [[10 20] [1 2]]))
(assert= '(111 222) (map + [1 2] [10 20] [100 200]))
(assert= '("o" "2" "tw") (re-seq #"\d|o(?=ne)|tw(?=o)" "one2two"))
(assert= "a" (re-find #"a(?!b)" "ab ac"))
(assert= "foobar" (re-matches #"foo(?=bar)bar" "foobar"))
(assert= nil (re-find #"a(?!b)" "ab"))
;; regex lookbehind: alternatives, nearest start first, codepoints, string start, empty body
(assert= ["b" nil "c" "b" ["b" "a"] "x" "x" "b" nil nil]
         [(re-find #"(?<=a)b" "ab") (re-find #"(?<!a)b" "ab") (re-find #"(?<=a|ab)c" "abc") (re-find #"(?<=a*)b" "aab")
          (re-find #"(?<=(a+))b" "aaab") (re-find #"(?<=é.)x" "é日x") (re-find #"(?<=\R)x" "\r\nx")
          (re-find #"(?<=(?<!x)a)b" "xab ab") (re-find #"(?<!)b" "ab") (re-find #"(?<=(?>a|ab))c" "abc")])
(assert= [nil "b" "" nil nil] [(re-find #"(?<=a)b" "b") (re-find #"(?<!a)b" "b") (re-find #"(?<!a)" "") (re-find #"(?<=a)" "") (re-find #"(?<=..)x" "éx")])
(assert= ["1,234,567" ["foo" "Bar"] '("b" "" "c") ["b" "b" nil] "ab"]
         [(str/replace "1234567" #"(?<=\d)(?=(\d{3})+$)" ",") (str/split "fooBar" #"(?<=[a-z])(?=[A-Z])") (re-seq #"(?<=,)[^,]*" "a,b,,c")
          (let [m (re-matcher #"(?<=a)b" "abab")] [(re-find m) (re-find m) (re-find m)]) (re-matches #"ab(?<=ab)" "ab")])
;; Java rejects these two
(assert= [["d" "bc"] ["ab" "a"]] [(re-find #"(?<=(a|bc)+)d" "abcd") (re-find #"(a|b)(?<=\1)b" "ab")])
;; a bounded lookbehind must not scan back to the start of the string
(assert= 200000 (count (re-seq #"(?<=,)a" (apply str (repeat 200000 ",a")))))

; (ns x) enters x: defs land under x/, syntax-quote qualifies defined syms
(ns clove.nstest)
(defn nstest-fn [v] v)
(def nstest-form `(nstest-fn 1))
(assert= 'clove.nstest/nstest-fn (first nstest-form))
(assert= :ok (case (first nstest-form) clove.nstest/nstest-fn :ok :nope))
(assert= 5 (nstest-fn 5))                  ; home-ns resolution
(assert= 6 (+ 1 5))                        ; core fns still reachable
(clove/in-ns* nil)

; batch 7: conj on lazy seqs, dynamic vars under ns, variadic set ops,
; mapv n-coll, sort-by comparator, alias-over-bare precedence
(assert= '(:x 0 1) (conj (take 2 (range 5)) :x))
(assert= '(:y :x 0) (conj (take 1 (range 5)) :x :y))
(ns clove.bindns)
(def ^:dynamic *bindns-probe* 1)
(assert= 9 (binding [*bindns-probe* 9] *bindns-probe*))
(assert= 1 *bindns-probe*)
(clove/in-ns* nil)
(assert= #{2} (set/intersection #{1 2} #{2 3} #{2}))
(assert= #{3} (set/difference #{1 2 3} #{1} #{2}))
(assert= #{1 2 3} (set/union #{1} #{2} #{3}))
(require '[clojure.set :as cset])
(assert= #{2} (cset/intersection #{1 2} #{2 3} #{2}))     ; vendor, not bare-2-arity
(assert= [3 6] (apply mapv + [[1 2] [2 4]]))
(assert= '([1 2 3] [1 2] [1]) (sort-by count > [[1] [1 2 3] [1 2]]))
(assert= '([1] [2] [3]) (sort-by first compare [[3] [1] [2]]))
(assert= 11 (count (re-matches #"(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)" "abcdefghij")))

; judge battery — scanner, element extents, correction building, end-to-end
(require '[judge])
(assert= 2 (count (judge/judge-forms "(+ 1 2)\n;; note\n(def x 1)\n")))
(assert= "(+ 1 2)" (:text (first (judge/judge-forms "(+ 1 2)\n(def x 1)"))))
(assert= [{:start 0 :end 14 :text "(test (f)\n  9)"}]
         (vec (judge/judge-forms "(test (f)\n  9)\n")))
(assert= 3 (count (judge/judge-elements "(test (+ 1 2) 3)")))
(assert= "(+ 1 2)" (let [[s e] (second (judge/judge-elements "(test (+ 1 2) 3)"))]
                     (subs "(test (+ 1 2) 3)" s e)))
(assert= "3" (let [[s e] (nth (judge/judge-elements "(test (+ 1 2) 3)") 2)]
               (subs "(test (+ 1 2) 3)" s e)))
(assert= "(test (+ 1 2) 3)"
         (judge/judge-correct "(test (+ 1 2))" (judge/judge-elements "(test (+ 1 2))") nil ["3"] ""))
(assert= "(test (+ 1 2) 3)"
         (judge/judge-correct "(test (+ 1 2) 99)" (judge/judge-elements "(test (+ 1 2) 99)") 2 ["3"] ""))
(assert= "'(1 2)" (judge/judge-pr (list 1 2)))
(assert= "[1 2]" (judge/judge-pr [1 2]))
(assert= "\"s\"" (judge/judge-pr "s"))
(assert= 1 (judge/judge-line-of "abc" 2))            ; line counting (char-aware)
(assert= 2 (judge/judge-line-of "a\nb\nc" 2))
(when clove-test-unix?  ; judge e2e + deps.edn walk-up run ./clove as a subprocess
; end-to-end: fill, apply, recheck green; normal run is a no-op
(spit "/tmp/clove-judge-e2e.clj"
      "(require '[judge :refer [test trust]])\n(defn dbl [x] (* 2 x))\n(test (dbl 21))\n(test (dbl 2) 5)\n")
(assert= 1 (:exit (sh "./clove judge /tmp/clove-judge-e2e.clj")))
(assert= 0 (:exit (sh "./clove judge -a /tmp/clove-judge-e2e.clj")))
(assert= 0 (:exit (sh "./clove judge /tmp/clove-judge-e2e.clj")))
(assert= true (str/includes? (slurp "/tmp/clove-judge-e2e.clj") "(test (dbl 21) 42)"))
(assert= true (str/includes? (slurp "/tmp/clove-judge-e2e.clj") "(test (dbl 2) 4)"))
(assert= 0 (:exit (sh "./clove /tmp/clove-judge-e2e.clj")))
(sh "rm -f /tmp/clove-judge-e2e.clj /tmp/clove-judge-e2e.clj.tested")

; bundle e2e: flags reach bundle.clj (the C gate used to reject anything but
; exactly 2 args), a script's -main is auto-called with argv, its int return
; is the exit status, and -m <ns> bundles a namespace + its transitive
; requires from *load-path*. --cflags=-O0 keeps the cc step fast AND
; regression-tests the flag path itself.
(sh "rm -rf /tmp/clove-bundle-e2e && mkdir -p /tmp/clove-bundle-e2e/src")
(spit "/tmp/clove-bundle-e2e/app.clj"
      "(defn -main [& args]\n  (println \"got\" (count args))\n  (if (= (first args) \"fail\") 3 0))\n")
(assert= 0 (:exit (sh "./clove bundle --cflags=-O0 /tmp/clove-bundle-e2e/app.clj /tmp/clove-bundle-e2e/app")))
(assert= "got 2\n" (:out (sh "/tmp/clove-bundle-e2e/app a b")))
(assert= 3 (:exit (sh "/tmp/clove-bundle-e2e/app fail")))
(spit "/tmp/clove-bundle-e2e/src/bndl_lib.clj" "(ns bndl-lib)\n(defn shout [s] (clojure.string/upper-case s))\n")
(spit "/tmp/clove-bundle-e2e/src/bndl_app.clj"
      "(ns bndl-app (:require [bndl-lib] [clojure.string :as str]))\n(defn -main [& args]\n  (println (bndl-lib/shout (str/join \"-\" args)))\n  0)\n")
(assert= 0 (:exit (sh "CLOVE_PATH=/tmp/clove-bundle-e2e/src ./clove bundle -m bndl-app --cflags=-O0 /tmp/clove-bundle-e2e/bapp")))
(assert= "X-Y\n" (:out (sh "/tmp/clove-bundle-e2e/bapp x y")))   ; runs w/o CLOVE_PATH: deps embedded
(sh "rm -rf /tmp/clove-bundle-e2e")

; project config: :paths from deps.edn/bb.edn feed *load-path*
(spit "/tmp/clove-deps-test.edn" "{:paths [\"a\" \"b\"] :deps {x {:mvn/version \"1\"}}}")
(assert= ["a" "b"] (clove/edn-paths "/tmp/clove-deps-test.edn"))
(assert= nil (clove/edn-paths "/tmp/clove-no-such-file.edn"))      ; missing -> nil
(spit "/tmp/clove-deps-test.edn" "{:deps {x {:mvn/version \"1\"}}}")
(assert= nil (clove/edn-paths "/tmp/clove-deps-test.edn"))         ; no :paths -> nil
(sh "rm -f /tmp/clove-deps-test.edn")
; walk-up: a deps.edn at the project root is found from a nested subdir, and
; its :paths resolve so `require` locates the lib (verified via a subprocess;
; $PWD captures this repo's clove before we cd into the temp project).
(sh "rm -rf /tmp/clove-wu && mkdir -p /tmp/clove-wu/p/lib /tmp/clove-wu/p/a/b")
(spit "/tmp/clove-wu/p/deps.edn" "{:paths [\"lib\"]}")
(spit "/tmp/clove-wu/p/lib/wu.clj" "(ns wu)\n(defn ping [] :pong)\n")
(assert= ":pong" (:out (sh "C=\"$PWD/clove\"; cd /tmp/clove-wu/p/a/b && \"$C\" -e \"(require '[wu]) (print (wu/ping))\"")))
(sh "rm -rf /tmp/clove-wu")
) ; end when-unix

; def docstrings, get-on-string, FIFO queue, lazy n-coll mapcat
(def clove-doc-probe "the docstring" 42)
(assert= 42 clove-doc-probe)
(def clove-str-probe "just-a-value")
(assert= "just-a-value" clove-str-probe)
(assert= \b (get "abc" 1))
(assert= nil (get "abc" 9))
(assert= :d (get "abc" 9 :d))
(assert= 1 (peek (conj clojure.lang.PersistentQueue/EMPTY 1 2 3)))     ; FIFO front
(assert= 2 (peek (pop (conj clojure.lang.PersistentQueue/EMPTY 1 2 3))))
(assert= 3 (count (conj clojure.lang.PersistentQueue/EMPTY 1 2 3)))
(assert= '(:a 1 :b 2) (mapcat (fn [a b] [a b]) [:a :b] [1 2]))
(assert= '(:r :u) (take 2 (mapcat (fn [a b] (repeat b a)) (cycle [:r :u]) (range 1 99))))
; chunked map/filter must not force unrealized lazy tails (iterate +
; take-while over-realization); iterate defers (f x)
(def clove-halt-seq
  (iterate (fn [x] (if (keyword? x) (throw (ex-info "forced past halt" {}))
                       (if (= x 3) :halted (inc x)))) 0))
(assert= '(0 1 2 3) (take-while (fn [x] (not= x :halted)) (map identity clove-halt-seq)))
(assert= '(0 2 4) (filter even? (take 6 (iterate inc 0))))
; multi-binding doseq; into low arities; transients callable
(assert= [[1 :x] [1 :y] [2 :x] [2 :y]]
         (let [acc (atom [])]
           (doseq [a [1 2] b [:x :y]] (swap! acc conj [a b]))
           @acc))
(assert= [1 2] (into [1 2]))
(assert= [] (into))
(assert= 20 ((transient [10 20 30]) 1))

; deep structures must not crash the GC mark (worklist, not recursion)
(assert= 20000 (count (reduce (fn [acc i] (cons i (lazy-seq acc))) nil (range 20000))))
(gc)
(assert= true (vector? (vec (range 3))))

; bounded regex quantifiers + Integer/toString
(assert= "aaa" (re-matches #"a{3}" "aaa"))
(assert= nil (re-matches #"a{3}" "aa"))
(assert= nil (re-matches #"a{3}" "aaaa"))
(assert= "aaa" (re-matches #"a{2,4}" "aaa"))
(assert= nil (re-matches #"a{2,4}" "aaaaa"))
(assert= "aaaaaa" (re-matches #"a{2,}" "aaaaaa"))
(assert= nil (re-matches #"a{2,}" "a"))
(assert= ["R 6 (#70c710)" "R" "6" "#70c710"]
         (re-matches #"(U|D|L|R) (\d+) \((#[0-9a-f]{6})\)" "R 6 (#70c710)"))
(assert= ["ab" "b"] (re-matches #"a(b){1}" "ab"))
(assert= "ff" (Integer/toString 255 16))
(assert= "101" (Integer/toString 5 2))
(assert= "1010" (Integer/toBinaryString 10))
(assert= "42" (Integer/toString 42))
(assert= "0" (Integer/toString 0 2))
; Negatives: toString/radix is SIGNED (Java prefixes '-'), toBinaryString is
; UNSIGNED (raw two's-complement word). Defining one as the other dropped the
; sign entirely -- (Integer/toBinaryString -1) was "1", and +2^54 and -2^54
; printed identically. Values below are byte-identical to the JVM.
(assert= "-101" (Integer/toString -5 2))
(assert= "-ff" (Integer/toString -255 16))
(assert= "11111111111111111111111111111011" (Integer/toBinaryString -5))   ; 32-bit
(assert= "11111111111111111111111111111111" (Integer/toBinaryString -1))
(assert= (apply str (repeat 64 "1")) (Long/toBinaryString -1))             ; 64-bit
(assert= "1111111111000000000000000000000000000000000000000000000000000000"
         (Long/toBinaryString (bit-shift-left 1023 54)))                   ; ten 1s, not one
; Long/MIN_VALUE: negating it overflows, so it must not be negated
(assert= "-1000000000000000000000000000000000000000000000000000000000000000"
         (Integer/toString -9223372036854775808 2))
(assert= "1000000000000000000000000000000000000000000000000000000000000000"
         (Long/toBinaryString -9223372036854775808))
; +2^54 and -2^54 must not render alike
(assert= false (= (Long/toBinaryString (bit-shift-left 1023 54))
                  (Long/toBinaryString (bit-shift-left 1 54))))

; lazy param destructuring (was: to_seq realized infinite seqs — 17GB)
(defn clove-lazy-destructure-probe [[x & xs]] (cons x (lazy-seq (clove-lazy-destructure-probe xs))))
(assert= '(0 1 2) (take 3 (clove-lazy-destructure-probe (range))))
(assert= [1 2 '(3 4)] (let [[a b & c] [1 2 3 4]] [a b c]))
(assert= [1 nil] (let [[a b] [1]] [a b]))

; mutable arrays as transients
(def clove-arr (int-array 5))
(assert= 0 (aget clove-arr 3))
(assert= 99 (aset clove-arr 2 99))
(assert= 99 (aget clove-arr 2))
(assert= 5 (alength clove-arr))
(assert= '(2 3 4) (map inc (byte-array [1 2 3])))
(assert= [7 8] (vec (int-array [7 8])))

; VM bughunt regressions (vm branch review, 2026-06-12)
(defmacro clove-vmtest-mym [a] :macro)
(def clove-vmtest-f (let [clove-vmtest-mym (fn [a] :local)] (fn [] (clove-vmtest-mym 1))))
(assert= :local (clove-vmtest-f))                       ; closure local shadows macro
(defn clove-vmtest-g [] (loop [x 0] (if (< x 3) (try (recur (inc x)) (catch Exception e :c)) x)))
(assert= 3 (clove-vmtest-g))                            ; recur through try in loop
(defn clove-vmtest-h [a] (loop [x 0] (if (< x 3) (try (recur (inc x))) [a x])))
(assert= [5 3] (clove-vmtest-h 5))      ; fn params not rebound by escaped recur
(defn clove-vmtest-fwd [x] (if x (clove-vmtest-mm 1 2) :no))
(assert= :no (clove-vmtest-fwd false))                  ; compiles the chunk
(defmacro clove-vmtest-mm [a b] (list '+ a b 100))
(assert= 103 (clove-vmtest-fwd true))                   ; late macro deopts to eval
(def clove-vmtest-r1 (let [clove-vmtest-twice (fn [x] (* 10 x))] (fn [y] (clove-vmtest-twice y))))
(defmacro clove-vmtest-twice [x] (list '* 5 x))
(assert= 50 (clove-vmtest-r1 5))                        ; captured local beats root macro
(defn clove-vmtest-or [or] (or 1 2))
(assert= 1 (clove-vmtest-or (fn [a b] :param)))         ; special form beats param (eval parity)
(assert= :threw (try (do ((fn [] (cond :x)))) (catch Exception e :threw)))  ; odd cond errors

; ── coroutines (the C primitive) + csp.clj (core.async) ──
; ── STM basics (no fibers needed): tx isolation, ops, guards ──
(def clove-stm-r1 (ref 100)) (def clove-stm-r2 (ref 0))
(assert= 30 (dosync (alter clove-stm-r1 - 30) (alter clove-stm-r2 + 30)))
(assert= [70 30] [@clove-stm-r1 @clove-stm-r2])
(assert= 7 (dosync (ref-set clove-stm-r2 7)))          ; ref-set returns the value
(assert= 2 (let [c (ref 0)] (dosync (commute c inc) (commute c inc))))
(assert= :threw (try (alter clove-stm-r1 inc) (catch Exception e :threw)))  ; no tx
(assert= :threw (try (ref-set clove-stm-r1 0) (catch Exception e :threw)))
(assert= :threw (try (dosync (io! :x)) (catch Exception e :threw)))  ; io! in tx
(assert= :ok (io! :ok))
(assert= 42 (sync nil 42))
(assert= 2 (let [n (ref 0)] (dosync (alter n inc) (dosync (alter n inc))) @n))  ; nested joins
; in-tx reads see in-tx writes; watches fire at commit with old and new
(assert= [5 6] (let [r (ref 5) saw (atom nil)]
                 (add-watch r :w (fn [k rf o n] (reset! saw [o n])))
                 (dosync (ref-set r 6) (ensure r))
                 @saw))
(assert= 6 (let [r (ref 5)] (dosync (alter r inc) @r)))   ; deref inside tx = tx value
(assert= 2 (let [r (ref 0)] (dosync (alter r inc) (commute r inc)) @r))   ; commute not re-applied over alter
(assert= 6 (let [r (ref 0)] (dosync (ref-set r 5) (commute r inc)) @r))  ; same for ref-set
(assert= [[0 2]] (let [r (ref 0) log (atom [])]                          ; one watch fire, not two
                   (add-watch r :k (fn [_ _ o n] (swap! log conj [o n])))
                   (dosync (alter r inc) (commute r inc)) @log))
(assert (nil? (get (int-array 4) 4294967296)))                ; get: 64-bit index must not truncate
(assert= :d (get (int-array 4) 4294967296 :d))

(when clove-test-coro?  ; coro through futures: all need the ucontext engine
(def clove-coro-g (coro/new (fn [] (coro/yield 1) (coro/yield 2) :done)))
(assert= :new (coro/status clove-coro-g))
(assert= 1 (coro/resume clove-coro-g))
(assert= 2 (coro/resume clove-coro-g))
(assert= :suspended (coro/status clove-coro-g))
(assert= :done (coro/resume clove-coro-g))
(assert= :dead (coro/status clove-coro-g))
; value passing + operands live on the vstack across a yield (segment save)
(def clove-coro-vp (coro/new (fn [] (+ 100 (* 2 (coro/yield :a))))))
(assert= :a (coro/resume clove-coro-vp))
(assert= 110 (coro/resume clove-coro-vp 5))             ; 100 + 2*5, partials survived
; a suspended coro holds the only refs to heap data across a GC
(def clove-coro-gc (coro/new (fn [] (let [v (vec (range 64))] (coro/yield :built) (reduce + v)))))
(coro/resume clove-coro-gc)
(gc)
(assert= 2016 (coro/resume clove-coro-gc))              ; sum 0..63, survived collection
; exceptions escape the body and propagate to the resumer
(def clove-coro-boom (coro/new (fn [] (coro/yield :ok) (throw (ex-info "x" {:n 9})))))
(assert= :ok (coro/resume clove-coro-boom))
(assert= 9 (try (coro/resume clove-coro-boom) (catch Exception e (:n (ex-data e)))))
; per-coro vstack: yield DEEP inside nested calls, with sibling coros resumed
; from separate top-level calls (caches absolute argv pointers — segment
; relocation used to corrupt this; each coro now keeps its own value stack)
(defn clove-coro-y3 [m] (coro/yield m))
(defn clove-coro-y2 [m] (+ 0 (clove-coro-y3 m)))
(defn clove-coro-y1 [m] (* 1 (clove-coro-y2 m)))
(def clove-coro-da (coro/new (fn [] (+ 100 (clove-coro-y1 :a1) (clove-coro-y1 :a2)))))
(def clove-coro-db (coro/new (fn [] (+ 200 (clove-coro-y1 :b1)))))
(coro/resume clove-coro-da)
(coro/resume clove-coro-db)
(assert= :a2 (coro/resume clove-coro-da 5))     ; sibling interleave, separate pump
(assert= 207 (coro/resume clove-coro-db 7))
(assert= 114 (coro/resume clove-coro-da 9))     ; 100 + 5 + 9, operands intact

(require '[csp :as clove-a])
; producer/consumer over a buffered channel
(def clove-csp-out (atom nil))
(let [ch (clove-a/chan 4)]
  (clove-a/go (dotimes [i 5] (clove-a/>! ch (* i i))) (clove-a/close! ch))
  (reset! clove-csp-out
    (clove-a/<!! (clove-a/go-loop [acc []]
                  (let [v (clove-a/<! ch)]
                    (if (nil? v) acc (recur (conj acc v))))))))
(assert= [0 1 4 9 16] @clove-csp-out)
; <!! of a go's return value
(assert= 4950 (clove-a/<!! (clove-a/go (reduce + (range 100)))))
; unbuffered rendezvous between two go blocks
(def clove-csp-pp (atom []))
(let [ping (clove-a/chan) pong (clove-a/chan)]
  (clove-a/go (dotimes [i 3] (clove-a/>! ping i) (swap! clove-csp-pp conj (clove-a/<! pong))))
  (clove-a/go-loop [] (let [v (clove-a/<! ping)] (clove-a/>! pong (* v 10)) (recur)))
  (clove-a/run!))
(assert= [0 10 20] @clove-csp-pp)
; alts! picks a ready channel
(assert= :hit (let [r (clove-a/chan 1)]
                (clove-a/<!! (clove-a/go (clove-a/>! r :hit) (first (clove-a/alts! [r]))))))

; ── futures & promises (fiber-scheduler-backed, blocking deref) ──
; NOTE: these run BEFORE any server test — the bare-@(promise) deadlock check
; below is only detectable while nothing is parked on an accept fd (a live
; server means "something could still deliver", so deref rightly blocks).
(assert= 3 @(future (+ 1 2)))
(assert= :fast (deref (future :fast) 100 :timeout))        ; timeout arity, realized in time
(assert= :timeout (deref (promise) 50 :timeout))           ; timeout arity, never delivered
(assert= :timeout (deref (future (Thread/sleep 1500) :slow) 30 :timeout))
; blocking deref of a promise delivered by a future (deref pumps the scheduler)
(assert= :delivered (let [p (promise)]
                      (future (Thread/sleep 20) (deliver p :delivered))
                      @p))
; a failed future throws at the deref site, wrapped in an ExecutionException
(assert= "boom" (try @(future (throw (ex-info "boom" {})))
                     (catch Exception e (ex-message (ex-cause e)))))
; deref of an undeliverable promise is a deadlock error, not a hang or nil
(assert= :deadlock (try @(promise) (catch Exception e :deadlock)))
(assert= [false true] (let [p (promise)] [(realized? p) (do (deliver p 1) (realized? p))]))
(assert= 1 (let [p (promise)] (deliver p 1) (deliver p 2) @p))   ; first deliver wins
(assert= true (let [f (future 1)] @f (and (realized? f) (future-done? f) (future? f))))
(assert= [true :cancelled] (let [f (future :never-runs)]
                             [(future-cancel f)
                              (try @f (catch Exception e :cancelled))]))
(assert= false (let [f (future 1)] @f (future-cancel f)))  ; too late to cancel
(assert= [2 4 6] (pvalues (+ 1 1) (+ 2 2) (+ 3 3)))
; fiber-aware Thread/sleep: two 200ms futures overlap instead of serializing.
; SELF-CALIBRATING: fixed wall-clock bounds flake on loaded/emulated CI
; runners (75ms and 350ms both did), so measure a single-future baseline and
; require the dual run to stay well under the 2x a serializing scheduler
; would take. (Skipped under GC stress, per file convention.)
(when-not (clove/env* "CLOVE_GC_STRESS")
  (assert= true (let [b0 (clove/now-ms*)
                      _ @(future (Thread/sleep 200) :warm)
                      base (max 1 (- (clove/now-ms*) b0))
                      t0 (clove/now-ms*)
                      f1 (future (Thread/sleep 200) :one)
                      f2 (future (Thread/sleep 200) :two)
                      ok (and (= :one @f1) (= :two @f2))
                      dual (- (clove/now-ms*) t0)]
                  (and ok (< dual (* 1.7 base))))))
; one shared scheduler: csp go blocks and futures pump each other
(assert= :from-future (let [ch (clove-a/chan 1)]
                        (future (clove-a/go (clove-a/>! ch :from-future)))
                        (clove-a/<!! ch)))
(assert= :from-go (let [p (promise)]
                    (clove-a/go (clove-a/<! (clove-a/timeout 15)) (deliver p :from-go))
                    @p))
; clojure.core.async on the shared scheduler: sleep in a go block parks the
; fiber (doesn't stall the loop), and @future inside a go block parks too
(require '[clojure.core.async :as clove-ca])
(when-not (clove/env* "CLOVE_GC_STRESS")
  (assert= true (let [b0 (clove/now-ms*)
                      _ (clove-ca/<!! (clove-ca/go (Thread/sleep 200) :warm))
                      base (max 1 (- (clove/now-ms*) b0))
                      t0 (clove/now-ms*)
                      c1 (clove-ca/go (Thread/sleep 200) :a)
                      c2 (clove-ca/go (Thread/sleep 200) :b)
                      ok (and (= :a (clove-ca/<!! c1)) (= :b (clove-ca/<!! c2)))
                      dual (- (clove/now-ms*) t0)]
                  (and ok (< dual (* 1.7 base))))))
(assert= 43 (let [f (future (Thread/sleep 10) 42)]
              (clove-ca/<!! (clove-ca/go (+ 1 @f)))))
(assert= :threaded (clove-ca/<!! (clove-ca/thread (Thread/sleep 10) :threaded)))

; async I/O event loop: a loopback echo server + client, both go blocks, served
; through poll() — no blocking, one thread
(def clove-csp-srv (tcp/listen 8094 "127.0.0.1"))
(clove-a/go (let [c (clove-a/accept! clove-csp-srv)]
             (clove-a/send! c (str "echo:" (clove-a/recv! c)))
             (tcp/close c)))
(assert= "echo:ping"
  (clove-a/<!! (clove-a/go (let [fd (tcp/connect "127.0.0.1" 8094)]
                           (clove-a/send! fd "ping")
                           (let [r (clove-a/recv! fd)] (tcp/close fd) r)))))
(tcp/close clove-csp-srv)
; combinators: merge (fan-in) + into (drain)
(assert= 136 (reduce + (clove-a/<!! (clove-a/into []
                         (clove-a/merge [(clove-a/to-chan! [1 2 3])
                                        (clove-a/to-chan! [10 20])
                                        (clove-a/to-chan! [100])])))))
; mult/tap: one source broadcast to two taps
(let [src (clove-a/chan) m (clove-a/mult src) t1 (clove-a/chan 8) t2 (clove-a/chan 8)]
  (clove-a/tap m t1) (clove-a/tap m t2)
  (clove-a/onto-chan! src [:a :b :c])
  (assert= [:a :b :c] (clove-a/<!! (clove-a/into [] t1)))
  (assert= [:a :b :c] (clove-a/<!! (clove-a/into [] t2))))
; pipe + take-n
(assert= [0 1 2 3 4]
  (let [to (clove-a/chan 4)] (clove-a/pipe (clove-a/to-chan! (range 50)) to)
       (clove-a/<!! (clove-a/take-n 5 to))))
; transducer channel: inc then keep evens
(assert= [2 4 6 8]
  (let [ch (clove-a/chan 16 (comp (map-xf inc) (filter-xf even?)))]
    (clove-a/go (dotimes [i 8] (clove-a/>! ch i)) (clove-a/close! ch))
    (clove-a/<!! (clove-a/into [] ch))))
; transducer channel: mapcat (one in, many out) + completion flush on close
(assert= [[0 1] [2 3] [4]]
  (let [ch (clove-a/chan 8 (partition-all 2))]
    (clove-a/go (dotimes [i 5] (clove-a/>! ch i)) (clove-a/close! ch))
    (clove-a/<!! (clove-a/into [] ch))))
; pub/sub: route by topic; non-subscribed topics are dropped
(let [in (clove-a/chan) p (clove-a/pub in :t) ca (clove-a/chan 8) da (clove-a/chan 8)]
  (clove-a/sub p :cat ca) (clove-a/sub p :dog da)
  (clove-a/go (doseq [m [{:t :cat :n 1} {:t :dog :n 2} {:t :cat :n 3} {:t :fish}]]
               (clove-a/>! in m)) (clove-a/close! in))
  (assert= [1 3] (mapv :n (clove-a/<!! (clove-a/into [] ca))))
  (assert= [2]   (mapv :n (clove-a/<!! (clove-a/into [] da)))))
; ── agents (Tier 3.6): serial actions on a drain fiber, error modes, watches ──
(def clove-ag (agent 0))
(send clove-ag inc) (send clove-ag inc) (send clove-ag + 5)
(assert= nil (await clove-ag))
(assert= 7 @clove-ag)
(assert= true (await-for 1000 clove-ag))
; :fail mode (default): deref keeps last value, send throws, restart reruns held queue
(def clove-agf (agent 10))
(send clove-agf (fn [_] (throw (ex-info "boom" {}))))
(send clove-agf inc)                       ; queued behind the failure -> held
(Thread/sleep 5)
(assert= true (some? (agent-error clove-agf)))
(assert= 10 @clove-agf)
(assert= :threw (try (send clove-agf inc) :sent (catch Exception e :threw)))
(restart-agent clove-agf 99)
(await clove-agf)
(assert= 100 @clove-agf)                   ; the held inc ran after restart
(assert= nil (agent-error clove-agf))
; :continue via error-handler: errors reported, queue keeps going
(def clove-ag-errs (atom 0))
(def clove-agc (agent 0 :error-handler (fn [a e] (swap! clove-ag-errs inc))))
(send clove-agc (fn [_] (throw (ex-info "x" {})))) (send clove-agc + 3)
(await clove-agc)
(assert= [3 1 :continue] [@clove-agc @clove-ag-errs (error-mode clove-agc)])
; watches are real on agents (fire per action, like ARef.notifyWatches)
(def clove-ag-log (atom []))
(def clove-agw (agent 1))
(add-watch clove-agw :w (fn [k r o n] (swap! clove-ag-log conj [o n])))
(send clove-agw inc) (await clove-agw)
(assert= [1 2] (first @clove-ag-log))
; ── STM refs: real conflict detection across fiber yields ──
; a tx that parks mid-body while the main thread commits under it RETRIES
(def clove-r (ref 0))
(def clove-tx-tries (atom 0))
(def clove-tx-f (future (dosync (swap! clove-tx-tries inc)
                               (let [v (alter clove-r inc)] (Thread/sleep 20) v))))
(Thread/sleep 5)
(dosync (alter clove-r + 100))             ; commit under the parked tx
(assert= 101 @clove-tx-f)                  ; retried: re-read 100, inc
(assert= 101 @clove-r)
(assert= 2 @clove-tx-tries)
; ensure participates in conflict detection (read-only retry)
(def clove-er (ref 1))
(def clove-er-f (future (dosync (let [v (ensure clove-er)] (Thread/sleep 20) v))))
(Thread/sleep 5)
(dosync (ref-set clove-er 2))
(assert= 2 @clove-er-f)
; commute never conflicts: re-applied on the latest value at commit
(def clove-cr (ref 0))
(def clove-cr-tries (atom 0))
(def clove-cr-f (future (dosync (swap! clove-cr-tries inc)
                               (commute clove-cr inc) (Thread/sleep 20) :done)))
(Thread/sleep 5)
(dosync (alter clove-cr + 100))
(assert= [:done 101 1] [@clove-cr-f @clove-cr @clove-cr-tries])
; sends inside a transaction are held until commit
(def clove-ag-tx (agent 0))
(dosync (send clove-ag-tx + 10) (send clove-ag-tx + 1))
(await clove-ag-tx)
(assert= 11 @clove-ag-tx)
; http.clj: a routed server + the client, full round-trip through the event loop
(require '[http :as clove-h])
(clove-h/serve 8093
  (clove-h/router [[:get  "/hi/:who" (fn [req] (str "hi " (:who (:params req))))]
                  [:post "/echo"    (fn [req] {:status 201 :body (:body req)})]]))
(assert= "hi bob" (:body (clove-a/<!! (clove-h/get "http://127.0.0.1:8093/hi/bob"))))
(let [r (clove-a/<!! (clove-h/post "http://127.0.0.1:8093/echo" "payload"))]
  (assert= 201 (:status r))
  (assert= "payload" (:body r)))
; http/serve binds LOOPBACK by default; it used to hardcode "0.0.0.0", exposing
; every served app -- and this suite's own port -- to the whole network. Both
; bindings answer identically on 127.0.0.1, so only the socket table tells them
; apart: ss on Linux, netstat on macOS, and the address separator differs
; (127.0.0.1:8093 vs 127.0.0.1.8093). Skips if neither tool is present.
(let [probe (cond (zero? (:exit (sh "command -v ss")))      "ss -tln"
                  (zero? (:exit (sh "command -v netstat"))) "netstat -an"
                  :else nil)]
  (if-not probe
    (println "SKIP: socket-table check (no ss or netstat)")
    (let [out (:out (sh (str probe " 2>/dev/null")))]
      (assert= true  (some? (re-find #"127\.0\.0\.1[.:]8093" out)))   ; loopback
      (assert= false (some? (re-find #"0\.0\.0\.0[.:]8093" out)))))) ; NOT all-interfaces
; the host argument still opts in explicitly
(clove-h/serve 8094
  (clove-h/router [[:get "/hi/:who" (fn [req] (str "hi " (:who (:params req))))]])
  "127.0.0.1")
(assert= "hi bob" (:body (clove-a/<!! (clove-h/get "http://127.0.0.1:8094/hi/bob"))))
; nrepl.clj: bencode round-trip + a concurrent server eval through the loop
(require '[nrepl :as clove-n])
(assert= [{"op" "eval" "id" "1" "code" "(+ 2 3)"} ""]      ; bencode encode/decode round-trip
         (clove-n/bdecode (clove-n/bencode {"op" "eval" "id" "1" "code" "(+ 2 3)"})))
(clove-n/start 8092)
; The read loop parks on POLLIN with no deadline. If the server fiber ever
; dies without closing the socket, recv! never returns, "done" never arrives,
; and the suite wedges at 100% CPU -- taking ./install.sh down with it. Race
; the reader against a timer so a stall FAILs loudly instead of hanging.
(let [reader (clove-a/go
               (let [fd (tcp/connect "127.0.0.1" 8092)]
                 (csp/send! fd (clove-n/bencode {"op" "eval" "id" "1" "code" "(+ 2 3)"}))
                 (csp/send! fd (clove-n/bencode {"op" "clone" "id" "2"}))
                 (loop [b ""]
                   (let [m (csp/recv! fd)]
                     (if (or (nil? m) (and (str/includes? (str b m) "new-session")
                                           (str/ends-with? (str b m) "4:doneee")))
                       (do (tcp/close fd) (str b m))
                       (recur (str b m)))))))
      ; timeout wins -> its closed chan delivers nil; the reader can only
      ; ever deliver a string, so nil? tells the two apart.
      resp (clove-a/<!! (clove-a/go
                         (let [[v _] (clove-a/alts! [reader (clove-a/timeout 10000)])]
                           (if (nil? v) ::nrepl-timeout v))))]
  (assert= false (= ::nrepl-timeout resp))                 ; reader stalled, not a protocol bug
  (assert= true (and (string? resp) (str/includes? resp "5:value1:5")))   ; value 5 came back
  (assert= true (and (string? resp) (str/includes? resp "4:done")))       ; status done
  ;; session ids are UUID-shaped: Conjure parses the first 8 chars as hex
  (assert= true (and (string? resp) (some? (re-find #"new-session36:[0-9a-f]{8}-" resp)))))
) ; end when-coro

; ── AoC regressions ──
; get on a transient vector (was returning nil for every index) — AoC 2017 d5
(let [t (transient [10 20 30])]
  (assert= 10 (get t 0))
  (assert= 30 (get t 2))
  (assert= nil (get t 9))
  (assert= :d (get t 9 :d))
  (assoc! t 0 99)
  (assert= 99 (get t 0)))
; hex (0x) and radix (NrDDD) integer literals — AoC 2021 d16
(assert= 138 0x8A)
(assert= 255 0xff)
(assert= 255 16rFF)
(assert= 10 2r1010)
(assert= 35 36rZ)
(assert= -16 -0x10)
(assert= 17 017)                                           ; leading 0 stays decimal (not octal)
(assert= 256 (+ 0xff 1))
(assert= 100000.0 1e5)                                     ; float reader unaffected
; trampoline: stack-safe mutual recursion (Clojure's escape hatch, no TCO)
(defn clove-tramp-ev? [n] (if (zero? n) true #(clove-tramp-od? (dec n))))
(defn clove-tramp-od? [n] (if (zero? n) false #(clove-tramp-ev? (dec n))))
(assert= true  (trampoline clove-tramp-ev? 100000))
(assert= false (trampoline clove-tramp-ev? 100001))
(assert= 42 (trampoline (fn [] 42)))                       ; non-fn result returned as-is
; ── general tail-call optimization (beyond Clojure) ──
; non-tail calls must NOT be mis-TCO'd (value is processed after the call)
(defn clove-tco-h [n] (if (zero? n) 0 (inc (clove-tco-h (dec n)))))
(assert= 100 (clove-tco-h 100))                             ; (inc (h …)) — not tail
(defn clove-tco-ten [x] (* x 10))
(assert= 24 (+ 1 (clove-tco-ten 2) 3))                      ; call value used in +
(assert= 100 (clove-tco-ten (clove-tco-ten 1)))              ; nested
(assert= 30 (and (clove-tco-ten 1) (clove-tco-ten 2) (clove-tco-ten 3)))
; deep proper tail calls (would overflow the C stack without TCO) — skip GC-stress
(defn clove-tco-ev? [n] (if (zero? n) true  (clove-tco-od? (dec n))))
(defn clove-tco-od? [n] (if (zero? n) false (clove-tco-ev? (dec n))))
(defn clove-tco-sum ([n] (clove-tco-sum n 0))                ; multi-arity self tail-call
  ([n acc] (if (zero? n) acc (clove-tco-sum (dec n) (+ acc n)))))
(when-not (clove/env* "CLOVE_GC_STRESS")
  (assert= true  (clove-tco-ev? 3000000))                   ; mutual recursion, 3M deep
  (assert= false (clove-tco-ev? 3000001))
  (assert= 500000500000 (clove-tco-sum 1000000)))           ; self tail-call, 1M deep
; nested tail call through a native: reduce → fn body (into s x) → into-impl.
; the sentinel owning the args must stay GC-rooted across the native dispatch
; (a `return apply(...)` would let -O2 free it mid-call) — AoC 2015 d18.
(assert= #{0 1 2 3 4 5} (reduce (fn [s x] (into s x)) #{} [#{0 1} #{2 3} #{4 5}]))
; lazy-seq consumers (first/reduce/nth) advance their arg slot, so realizing a
; deep prefix stays O(1) live instead of O(n) — these would crawl/OOM before the
; seq1_slot fix. Skip GC-stress (realizes millions of cells). AoC 2015 d11.
(when-not (clove/env* "CLOVE_GC_STRESS")
  (assert= 3000000 (first (filter #(= % 3000000) (iterate inc 0))))
  (assert= 2000000 (nth (iterate inc 0) 2000000))
  (assert= 4499998500000 (reduce + 0 (take 3000000 (iterate inc 0)))))
; huge apply: splicing > vstack-cap args must not overflow (heap argv path) —
; AoC 2016 d16 / 2021 d20. Skip under GC stress (too slow with 1.1M elements).
(when-not (clove/env* "CLOVE_GC_STRESS")
  (assert= 1100000 (count (apply str (repeat 1100000 "x"))))        ; native, lazy seq
  (assert= 1100000 (apply + (repeat 1100000 1)))                    ; native +
  (assert= 1100000 (count (apply concat (repeat 1100000 [1]))))     ; lazy concat fn
  (assert= 1100000 (apply (fn [& xs] (count xs)) (repeat 1100000 1)))) ; user variadic fn

; ── sorted collections (comparator-ordered set/map: CLOVE_SORTED) ──
(assert= [1 2 3] (vec (sorted-set 3 1 2 1)))            ; ordered + deduped
(assert= [3 2 1] (vec (sorted-set-by > 1 2 3)))         ; custom comparator
(assert= [[:a 1] [:b 2] [:c 3]] (vec (sorted-map :c 3 :a 1 :b 2)))
(assert= true  (sorted? (sorted-set 1)))
(assert= true  (set? (sorted-set 1)))
(assert= true  (map? (sorted-map :a 1)))
(assert= false (sorted? #{1 2}))
; key identity is the comparator: cmp-equal keys collapse
(assert= 1 (count (sorted-set-by (fn [a b] (compare (count a) (count b))) "aa" "bb")))
; conj / disj / assoc / dissoc / get / contains?
(assert= [0 1 2 3 5] (vec (conj (sorted-set 1 2 3) 5 0)))
(assert= [1 3] (vec (disj (sorted-set 1 2 3) 2)))
(assert= 2 (get (sorted-map :a 1 :b 2) :b))
(assert= 99 (get (sorted-map :a 1) :z 99))
(assert= 2 ((sorted-map :a 1 :b 2) :b))                 ; callable as a fn
(assert= [[:a 1] [:c 3]] (vec (dissoc (sorted-map :a 1 :b 2 :c 3) :b)))
(assert= true (contains? (sorted-set 1 2) 2))
(assert= false (contains? (sorted-set 1 2) 9))
; = and hash agree with the hash-set/map category (so usable as map keys)
(assert= true (= (sorted-set 1 2 3) #{3 2 1}))
(assert= true (= (sorted-map :a 1 :b 2) {:b 2 :a 1}))
(assert= false (= (sorted-set 1 2) #{1 2 3}))
(assert= true (= (hash (sorted-set 1 2)) (hash #{1 2})))
(assert= :x (get {(sorted-set 1 2) :x} (sorted-set 2 1)))
; range queries
(assert= [5 6 7 8 9] (vec (subseq (apply sorted-set (range 10)) >= 5)))
(assert= [3 4 5 6] (vec (subseq (apply sorted-set (range 10)) > 2 < 7)))
(assert= [9 8 7 6 5] (vec (rsubseq (apply sorted-set (range 10)) >= 5)))
(assert= [9 8 7 6 5 4 3 2 1 0] (vec (rseq (apply sorted-set (range 10)))))
; seq-derived ops, empty preserves type, into/merge
(assert= [:a :b :c] (keys (sorted-map :c 3 :a 1 :b 2)))
(assert= [1 2 3] (vals (sorted-map :c 3 :a 1 :b 2)))
(assert= 15 (reduce + 0 (sorted-set 1 2 3 4 5)))
(assert= [1 2 3] (vec (into (sorted-set) [3 1 2 3])))
(assert= true (sorted? (empty (sorted-set 1))))
(assert= {:a 1 :b 2} (merge (sorted-map :a 1) {:b 2}))
(assert= true (sorted? (merge (sorted-map :a 1) {:b 2})))
; weight-balanced tree stays balanced: 50k ASCENDING inserts (worst case for a
; naive BST) + deletes must be O(n log n), not O(n^2). Skip under GC stress.
(when-not (clove/env* "CLOVE_GC_STRESS")
  (let [n 50000
        s (reduce conj (sorted-set) (range n))]
    (assert= n (count s))
    (assert= true (= (seq s) (range n)))                  ; ordered
    (assert= true (contains? s 25000))
    (assert= 5 (count (subseq s >= (- n 5))))
    (assert= (range 1 n 2) (seq (reduce disj s (range 0 n 2))))))

; ── clojure.core.async (vendored, coroutine-backed) ──
(when clove-test-coro?
(require '[clojure.core.async :as async])
(assert= 3 (async/<!! (async/go (+ 1 2))))                  ; go + blocking take
(let [c (async/chan)]                                       ; unbuffered rendezvous
  (async/go (async/>! c :hi))
  (assert= :hi (async/<!! (async/go (async/<! c)))))
(let [bc (async/chan 4)]                                    ; buffered producer/consumer
  (async/go (doseq [i (range 5)] (async/>! bc i)) (async/close! bc))
  (assert= [0 1 2 3 4]
           (async/<!! (async/go (loop [acc []]
                                  (let [v (async/<! bc)]
                                    (if (nil? v) acc (recur (conj acc v)))))))))
(let [jobs (async/chan 10) out (async/chan 10)]             ; 3-worker pool
  (dotimes [_ 3]
    (async/go (loop [] (when-let [j (async/<! jobs)] (async/>! out (* j j)) (recur)))))
  (async/go (doseq [j (range 1 6)] (async/>! jobs j)) (async/close! jobs))
  (assert= [1 4 9 16 25]
           (sort (async/<!! (async/go (loop [acc [] n 0]
                                        (if (< n 5) (recur (conj acc (async/<! out)) (inc n)) acc)))))))
(assert= [:nothing :default]                                ; alts! :default
         (async/<!! (async/go (async/alts! [(async/chan)] :default :nothing))))
(assert= (range 5) (async/<!! (async/into [] (async/to-chan! (range 5)))))  ; combinators
(let [t0 (clove/now-ms*)]                                    ; timeout actually waits
  (async/<!! (async/timeout 30))
  (assert= true (>= (- (clove/now-ms*) t0) 25)))

; ── refer of a core-shadowing name is a per-ns (user) alias, NOT a global clobber ──
(assert= 6 (clojure.core/reduce + [1 2 3]))            ; core reduce intact before
(require '[clojure.core.async :refer [reduce]])        ; shadows reduce in `user`
(assert= 6 (clojure.core/reduce + [1 2 3]))            ; core reduce STILL intact
(assert= 24 (clojure.core/reduce * [1 2 3 4]))         ; and other core fns (frequencies etc.)
(assert= {:a 2 :b 1} (frequencies [:a :a :b]))         ; frequencies uses reduce internally
(assert= 10 (async/<!! (reduce + 0 (async/to-chan! [1 2 3 4]))))  ; referred reduce = async/reduce
(require '[clojure.core :refer [reduce]])              ; re-refer RESTORES core reduce
(assert= 6 (reduce + [1 2 3]))                         ; 2-arity works again for tests below
) ; end when-coro

; ── namespaced :keys destructuring binds the BARE local (Clojure semantics) ──
(assert= [1 2] (let [{:keys [a/b c]} {:a/b 1 :c 2}] [b c]))
(assert= 9 (let [{:keys [:ns/foo]} {:ns/foo 9}] foo))
(assert= 5 (let [{:keys [n/y] :or {y 5}} {}] y))        ; :or keys on the bare name
; ── multi-coll transducers (sequence/into with several colls) ──
(assert= '([:a 1] [:b 2]) (sequence (map conj) [[:a] [:b]] [1 2]))
(assert= '([1 3] [2 4]) (sequence (map vector) [1 2] [3 4]))

; ── case with a multi-constant clause key built by a macro (a LAZY seq) ──
(assert= :b (case :y (:x :y :z) :b :other))                 ; literal list
(assert= :b (let [k (map identity [:x :y])]                 ; lazy-seq clause key (hiccup)
              (eval (list 'case :y k :b :other))))
; ── (str deftype) routes to its toString; pr-str keeps the structural form ──
(deftype Boxed [v] Object (toString [_] (str "Box:" v)))
(assert= "Box:7" (str (->Boxed 7)))
; ── thread-binding primitives (with-bindings / push-/pop-) ──
(def ^:dynamic *probe* 1)
(assert= 10 (with-bindings {(var *probe*) 10} *probe*))
(assert= 1 *probe*)                                          ; restored
; ── host method stubs ──
(assert= "hello" (.replace "heLLo" "LL" "ll"))
(assert= "42" (String/valueOf 42))

; ── :pre / :post conditions (% is the return value) ──
(defn pp-checked [x] {:pre [(pos? x)] :post [(> % x)]} (* x 2))
(assert= 6 (pp-checked 3))
(assert= true (try (pp-checked -1) false (catch AssertionError e (clojure.string/includes? (ex-message e) "Assert"))))
; ── partition 4-arity (pad) + when-first ──
(assert= '((1 2 3) (4 5 :p)) (partition 3 3 [:p :p] [1 2 3 4 5]))
(assert= :a (when-first [x [:a :b]] x))
(assert= nil (when-first [x []] x))
; ── clojure.string completeness under a non-:str alias ──
(assert= ["ab" "Foo" "cba"] (let [s clojure.string/triml] [(clojure.string/trimr "ab  ") (clojure.string/capitalize "foo") (clojure.string/reverse "abc")]))
; ── qualified host constructor resolves to the short ctor ──
(assert= "" (str (java.io.StringWriter.)))

; ── friendlier error messages name the value's type / the fn ──
(defn- emsg [f] (try (f) "no-error" (catch Exception e (ex-message e))))
(assert= true (clojure.string/includes? (emsg #(+ 1 :x)) "got a keyword"))
(assert= true (clojure.string/includes? (emsg #(42 1)) "not callable"))
(assert= true (clojure.string/includes? (emsg #(count 5)) "not countable"))
(assert= true (clojure.string/includes? (emsg #(swap! {} inc)) "expected an atom"))
(assert= true (clojure.string/includes? (emsg #((fn ([a] a)) 1 2)) "no matching arity"))

; ── *out* / *err*: print routes through the *out* var; with-out-str captures ──
(assert= "a\nb" (with-out-str (println "a") (print "b")))
(assert= "x12" (with-out-str (print "x") (pr 1) (print 2)))
(assert= "" (with-out-str (binding [*out* *err*] (println "to stderr"))))  ; not captured

; ── regex backreferences \1..\9 ──
(assert= ["aa" "a"] (re-find #"(\w)\1" "aa"))
(assert= nil (re-find #"(\w)\1" "ab"))
(assert= ["abba" "a" "b"] (re-matches #"(.)(.)\2\1" "abba"))      ; palindrome
(assert= ["the the" "the"] (re-find #"(\w+) \1" "the the end"))   ; doubled word
(assert= ["<b>x</b>" "b"] (re-find #"<(\w+)>.*</\1>" "<b>x</b>")) ; matching tag

; ── clj-yaml.core: pure-Clojure YAML subset (no SnakeYAML) ──
(require '[clj-yaml.core :as yaml])
(assert= {:name "Alex" :age 42 :ok true :nil nil}
         (yaml/parse-string "name: Alex\nage: 42\nok: true\nnil: null"))
(assert= {:server {:host "localhost" :port 8080}}
         (yaml/parse-string "server:\n  host: localhost\n  port: 8080"))
(assert= {:fruits ["apple" "banana"]}              ; seq value flush with key
         (yaml/parse-string "fruits:\n- apple\n- banana"))
(assert= [{:name "a" :id 1} {:name "b" :id 2}]      ; compact "- key: val"
         (yaml/parse-string "- name: a\n  id: 1\n- name: b\n  id: 2"))
(assert= {:nums [1 2 3] :pt {:x 1 :y 2}}            ; flow collections
         (yaml/parse-string "nums: [1, 2, 3]\npt: {x: 1, y: 2}"))
(assert= {:a "hello: world" :b "it's ok"}           ; quoted scalars
         (yaml/parse-string "a: \"hello: world\"\nb: 'it''s ok'"))
(assert= {:a 1 :b 2}                                 ; comments + doc markers
         (yaml/parse-string "---\n# top\na: 1 # trailing\nb: 2\n..."))
(assert= {"a" 1 "b" 2} (yaml/parse-string "a: 1\nb: 2" :keywords false))
(assert= {:script "line1\nline2\n"}                 ; literal block scalar
         (yaml/parse-string "script: |\n  line1\n  line2\n"))
(assert= {:text "a b\n"}                             ; folded block scalar
         (yaml/parse-string "text: >\n  a\n  b\n"))
(let [data {:name "config" :count 3 :tags ["x" "y"] :nested {:a 1 :b [2 3]}}]
  (assert= data (yaml/parse-string (yaml/generate-string data))))  ; round-trip
;; bug-pass fixes (2026-06-28)
(assert= {:desc "First.\n\nSecond.\n"}               ; block scalar interior blanks
         (yaml/parse-string "desc: |\n  First.\n\n  Second.\n"))
(assert= {:a 1} (yaml/parse-string "a: 1\n---\nb: 2\n"))   ; multi-doc → first
(assert= {:a 1 :b 2} (yaml/parse-string "a: 1\n\nb: 2"))   ; blank lines between keys
(assert= "123456789012345678901234567890"             ; out-of-range int kept as string
         (:n (yaml/parse-string "n: 123456789012345678901234567890")))

; ── regex: capturing groups inside +/{n}/{n,m} numbered correctly (last wins) ──
(assert= ["abc" "c"] (re-find #"(.)+" "abc"))
(assert= ["abc" "c"] (re-find #"(.){3}" "abc"))
(assert= ["aa" "a" nil] (re-find #"(a)+(b)?" "aa"))        ; following group not leaked
(assert= ["12-x" "2" "x"] (re-find #"(\d)+-(\w)" "12-x"))

; ── str/replace / replace-first dispatch on a regex pattern (Clojure semantics) ──
(assert= "a-b-c" (clojure.string/replace "a.b.c" #"\." "-"))
(assert= "hello_world" (clojure.string/replace "hello world" #"\s+" "_"))
(assert= "01/2024-02" (clojure.string/replace "2024-01-02" #"(\d+)-(\d+)" "$2/$1"))
(assert= "X a a" (clojure.string/replace-first "a a a" #"a" "X"))
(assert= "a-b-c" (clojure.string/replace "a.b.c" "." "-"))  ; plain string still literal

; ── parse-long overflow → nil (was clamped to Long/MAX) ──
(assert= nil (parse-long "123456789012345678901234567890"))
(assert= 42 (parse-long "42"))

; ── friendlier / consistent error messages ──
(defn- emsg2 [f] (try (f) "no-error" (catch Exception e (ex-message e))))
(assert= true (clojure.string/includes? (emsg2 #(inc :a)) "got a keyword"))
(assert= true (clojure.string/includes? (emsg2 #(bit-and :a 1)) "bit-and"))      ; not bit_and
(assert= true (clojure.string/includes? (emsg2 #(/ 1 0)) "Divide by zero"))
(assert= true (clojure.string/includes? (emsg2 #(nth [1 2 3] 9)) "length 3"))
(assert= true (clojure.string/includes? (emsg2 #(deref 5)) "derefable"))
(assert= true (clojure.string/includes? (emsg2 #(compare 1 "a")) "not comparable"))
(assert= true (clojure.string/includes? (emsg2 #(:a :b :c :d)) "1 or 2"))         ; arity

; ── markdown: CommonMark flanking (no spurious emphasis), coalesced text ──
(require '[nextjournal.markdown :as md])
(assert= [:div [:p "snake_case_var"]] (md/->hiccup "snake_case_var"))
(assert= [:div [:p "2 * 3 * 4"]] (md/->hiccup "2 * 3 * 4"))
(assert= [:div [:p "x " [:em "y"] " z"]] (md/->hiccup "x *y* z"))
(assert= [:div [:h1 {:id "hello-world"} "Hello World"]] (md/->hiccup "# Hello World"))

; ── babashka.cli: negative-number values + collection coercion ──
(require '[babashka.cli :as cli])
(assert= {:threshold -5} (cli/parse-opts ["--threshold" "-5"] {:coerce {:threshold :int}}))
(assert= {:id [1 2]} (cli/parse-opts ["--id" "1" "--id" "2"] {:coerce {:id [:int]}}))
; Short flags take a value, like real babashka.cli -- and like the --flag
; branch already did. Assuming `true` dropped the value AND let it fall to
; the positional branch, so -n 2 file yielded {:args ["2" "file"]}.
(assert= {:limit "2"} (cli/parse-opts ["-n" "2"] {:alias {:n :limit}}))
(assert= {:n "2"}     (cli/parse-opts ["-n" "2"] {}))            ; alias only renames
(assert= 2            (:limit (cli/parse-opts ["-n" "2"] {:alias {:n :limit}
                                                          :coerce {:limit :int}})))
(assert= {:args ["file.txt"] :opts {:limit "2"}}                 ; no phantom positional
         (cli/parse-args ["-n" "2" "file.txt"] {:alias {:n :limit}}))
(assert= {:limit "-5"} (cli/parse-opts ["-n" "-5"] {:alias {:n :limit}}))  ; negatives are values
(assert= {:verbose true} (cli/parse-opts ["-v"] {:alias {:v :verbose}}))   ; bare flag still true
(assert= {:verbose true :limit "3"}                              ; flag then flag-with-value
         (cli/parse-opts ["-v" "-n" "3"] {:alias {:v :verbose :n :limit}}))

;; ── second bug pass (2026-06-28): differential-tested against real Clojure ──
; doubles print at full precision (was %g, 6 sig figs), Clojure Double.toString style
(assert= "0.3333333333333333" (pr-str (/ 1.0 3.0)))
(assert= "1.2100000000000002" (pr-str (* 1.1 1.1)))
(assert= "1.0" (pr-str 1.0))
(assert= "1000000.0" (pr-str 1000000.0))
(assert= "1.0E10" (pr-str 1.0e10))
(assert= "1.0E-6" (pr-str 0.000001))
(assert= "##Inf" (pr-str (/ 1.0 0.0)))
(assert= "##-Inf" (pr-str (/ -1.0 0.0)))
(assert= "##NaN" (pr-str (Math/sqrt -1)))
; regex: lazy/possessive counted quantifiers, word boundaries
(assert= "aa" (re-find #"a{2,4}?" "aaaa"))
(assert= "aaa" (re-find #"a++" "aaa"))
(assert= "cat" (re-find #"\bcat\b" "the cat sat"))
(assert= "var" (re-find #"\Bvar" "myvar"))
; str/split: limit, negative limit, empty pattern, empty input
(assert= ["a" "b,c,d"] (clojure.string/split "a,b,c,d" #"," 2))
(assert= ["a" "b" "" "" ""] (clojure.string/split "a,b,,," #"," -1))
(assert= ["a" "b" "c"] (clojure.string/split "abc" #""))
(assert= [""] (clojure.string/split "" #","))
(assert= [] (clojure.string/split ",," #","))
; str/replace: function replacement, backslash escapes; replace-first zero-width at EOS
(assert= "a[1]b[2]" (clojure.string/replace "a1b2" #"\d" (fn [m] (str "[" m "]"))))
(assert= "a<1>" (clojure.string/replace "a1" #"(\d)" (fn [[_ g]] (str "<" g ">"))))
(assert= "a$c" (clojure.string/replace "abc" #"b" "\\$"))
(assert= "abcX" (clojure.string/replace-first "abc" #"$" "X"))
; misc number / seq / destructure fixes
(assert= -2 (Math/round -2.5))               ; Java half-up (was -3)
(assert= 0 (Math/round -0.5))
(assert= '(1.0 1.5 2.0 2.5) (range 1.0 3.0 0.5))   ; range accepts floats
(assert= nil (nth nil 0))                    ; nth on nil
(assert= :d (nth nil 5 :d))
(assert= nil (parse-long " 42"))             ; leading whitespace rejected
(assert= [1 2] (let [{:strs [a b]} {"a" 1 "b" 2}] [a b]))      ; :strs destructure
(assert= [3 4] (let [{:syms [p q]} '{p 3 q 4}] [p q]))         ; :syms destructure
(assert= false ((some-fn neg? even?) 3))     ; some-fn returns false not nil
(assert= [1 2] (swap-vals! (atom 1) inc))
(assert= [1 9] (reset-vals! (atom 1) 9))

; ── lazy + chunked range (perf pass) ──
(assert= '(0 1 2 3 4) (take 5 (range)))                 ; (range) is infinite
(assert= '(1000000 1000001 1000002) (take 3 (drop 1000000 (range)))) ; deep lazy
(assert= '() (range 5 5))                               ; empty range → ()
(assert= '(0 1 2) (range 3))                            ; small bounded (eager path)
(assert= 5000 (count (range 5000)))                     ; crosses chunk boundary
(assert= 4999 (last (range 5000)))
(assert= 50 (nth (range 100) 50))
(assert= 8390656 (apply + (range 4097)))                ; crosses eager threshold
                                                        ; (reduce is core.async's here)
(assert= [1 2 3 4 5] (into [] (map inc (range 5))))
(assert= 10 (count (filter even? (range 20))))          ; lazy range through filter

; ── differential bug-hunt + fuzzer fixes ──
(require '[clojure.set :as cset2])
(assert= "5" (clojure.string/join "," [5]))             ; join single elt → string
(assert= "1-2-3" (clojure.string/join "-" [1 2 3]))
(assert= true (sorted? (cset2/union (sorted-set 3 1) (sorted-set 2 5))))   ; type preserved
(assert= '(1 2 3 5) (seq (cset2/union (sorted-set 3 1) (sorted-set 2 5))))
(assert= true (sorted? (cset2/intersection (sorted-set 1 2 3 4) (sorted-set 2 3))))
(assert= 63 (reduce-kv + 0 [10 20 30]))                 ; reduce-kv on a vector
(assert= [[0 :x] [1 :y]] (reduce-kv (fn [a k v] (conj a [k v])) [] [:x :y]))
(assert= '(1 1) (reductions (fn [a b] (reduced a)) [1 2 3]))  ; reductions honors reduced
(assert= [:a 2 :a] (into [] (replace {1 :a}) [1 2 1]))  ; replace transducer arity
(assert= [0 1 2] (into [] (random-sample 1.0) (range 3))) ; random-sample transducer arity
(assert= :a/b (keyword "a" "b"))                        ; 2-arg keyword keeps ns
(assert= "a" (namespace (keyword "a" "b")))
(assert= "b" (ex-message (ex-cause (ex-info "a" {} (ex-info "b" {})))))  ; ex-info cause
(assert= "#\"ab.c\"" (pr-str #"ab.c"))                  ; regex prints as #"..."
(assert= 3 (read-string "#_ #_ 1 2 3"))                 ; nested discard
(assert= [1 3] (read-string "[1 #_2 3]"))
(do (defmulti mmf identity) (defmethod mmf :a [_] 1) (defmethod mmf :default [_] 0)
    (assert= true (contains? (methods mmf) :a))          ; method table visible
    (assert= 1 ((get-method mmf :a) nil))
    (remove-method mmf :a)
    (assert= 0 (mmf :a)))                                ; remove-method works
(do (defmulti mmg identity) (prefer-method mmg :a :b)
    (assert= {:a #{:b}} (prefers mmg)))

; ── backlog fixes ──
(assert= 1 (into [] (halt-when odd?) [2 4 6 1 8]))      ; halt-when terminates
(assert= 4 (transduce (halt-when #(> % 3)) conj (range 10)))
(do (defprotocol Pml (gml [this] [this x]))             ; multi-arity protocol via extend-type
    (extend-type java.lang.String Pml (gml ([s] s) ([s x] (str s x))))
    (assert= ["a" "ab"] [(gml "a") (gml "a" "b")]))
(assert= "\\µ" (pr-str (char 181)))                     ; char >127 prints literal (µ = 181)
(assert= 17 017)                                        ; leading zero stays decimal (kept)
(assert= "(0 1 2 ...)" (binding [*print-length* 3] (pr-str (range 10))))
(assert= "[1 2 ...]" (binding [*print-length* 2] (pr-str [1 2 3 4 5])))
(assert= "(1 (2 #))" (binding [*print-level* 2] (pr-str '(1 (2 (3 (4)))))))
(assert= 1 (:person/name #:person{:name 1 :age 2}))     ; namespaced map literal
(assert= 1 (:bare #:m{:_/bare 1 :x 2}))                 ; :_/k means no namespace
(assert= "R" (str (reify Object (toString [_] "R"))))   ; reify toString via str
(assert= true (isa? java.lang.String java.lang.Object)) ; Object universal super
(assert= true (isa? [java.lang.String java.lang.Long] [java.lang.Object java.lang.Object]))
(do (derive ::cat ::feline)                             ; hierarchy 3-arg forms
    (assert= true (isa? (make-hierarchy) ::cat ::feline))
    (assert= #{::feline} (parents (make-hierarchy) ::cat)))
(do (derive ::ha ::hx) (derive ::ha ::hy)               ; prefer-method disambiguates dispatch
    (defmulti pmf identity) (defmethod pmf ::hx [_] :x) (defmethod pmf ::hy [_] :y)
    (prefer-method pmf ::hx ::hy)
    (assert= :x (pmf ::ha)))

; ── doall/dorun force side effects (were no-op stubs); chunked repeat/repeatedly ──
(assert= 3 (let [a (atom 0)] (doall (map (fn [_] (swap! a inc)) [1 2 3])) @a))
(assert= 5 (let [a (atom 0)] (dorun (map (fn [_] (swap! a inc)) (range 5))) @a))
(assert= '(2 3 4) (doall (map inc [1 2 3])))
(assert= nil (dorun (range 3)))
(assert= [:x :x :x] (vec (repeat 3 :x)))
(assert= 1000 (count (vec (repeat 1000 0))))             ; (vec (repeat ...)) grid-init idiom
(assert= '(0 0 0 0 0) (take 5 (repeat 0)))
(assert= '(:y :y :y) (take 3 (repeat :y)))
(assert= 7 (let [a (atom 0)] (last (repeatedly 7 #(swap! a inc)))))
; for: innermost simple binding compiles to map (no mapcat+concat); all forms intact
(assert= '(1 4 9) (for [x [1 2 3]] (* x x)))
(assert= '([1 3] [1 4] [2 3] [2 4]) (for [x [1 2] y [3 4]] [x y]))
(assert= '(0 2 4) (for [x (range 5) :when (even? x)] x))
(assert= '(0 10 20) (for [x (range 3) :let [y (* x 10)]] y))
(assert= '(nil nil) (for [x [1 2]] nil))   ; for keeps nil bodies (uses map, not keep)
(assert= '(0 1 4 9 16) (take 5 (for [x (range)] (* x x))))  ; still lazy/infinite
(assert= [] (vec (repeat 0 :x)))

; ── bugs found by the AoC fleet (2026-07-01) ──
; sort re-entrancy: a nested sort inside the comparator/keyfn clobbered the
; global sort state → NULL-fn apply segfault (AoC 2023 d7 camel cards)
(assert= 1000 (count (sort-by (fn [x] (vec (sort > (vals (frequencies (str "x" (mod x 13))))))) (range 1000))))
(assert= '(7 11 3 14) (sort-by (fn [x] (vec (sort > [(mod x 3) (mod x 5)]))) [14 3 7 11]))
(assert= true (empty? (sorted-set)))                     ; was: "not a collection" error
(assert= false (empty? (sorted-set 1)))
(assert= true (empty? (sorted-map)))
(assert= 5 (first (keep-indexed (fn [i n] (when (= n 5) i)) (iterate inc 0))))  ; lazy now
(assert= '([0 :a] [1 :b]) (map-indexed vector [:a :b]))
(assert= '(0 1 2) (for [a (range 5) :while (< a 3)] a))  ; :while in for
(assert= '([1 0] [2 0] [2 1] [3 0] [3 1] [3 2]) (for [x [1 2 3] y (range 9) :while (< y x)] [x y]))
(assert= 7 (nth (long-array 5 7) 3))                     ; 2-arity int/long-array
; doseq modifiers (:let/:when/:while) + get-semantics map destructuring
(assert= "1 2\n" (with-out-str (doseq [x [[1 2]] :let [[a b] x]] (println a b))))
(assert= "1\n3\n" (with-out-str (doseq [x [1 2 3] :when (odd? x)] (println x))))
(assert= "0\n1\n2\n" (with-out-str (doseq [x (range 9) :while (< x 3)] (println x))))
(assert= [5 6] (let [{c 0 d 1} [5 6]] [c d]))            ; int-key destructure on vector
(assert= '(1) (for [x [[1 2]] :let [{a 0} x]] a))

; ── load-file evaluates top-level forms in the ROOT env ──
; A required file defining (defn paths ...) used to resolve its own call sites
; to require-one's `paths` let-local (the candidate-file lazy seq) instead.
(spit "clove_shadowtest.clj"   ; require munges - to _ when resolving files
      "(ns clove-shadowtest)\n(defn paths [a b] [(str a b)])\n(def result (first (paths \"x\" \"y\")))\n")
(require 'clove-shadowtest)
(assert= "xy" clove-shadowtest/result)
(sh "rm -f clove_shadowtest.clj")

; ── namespace-object layer: *ns*/find-ns/all-ns/ns-publics + private vars ──
(spit "clove_nstest_a.clj"
      (str "(ns clove-nstest-a)\n"
           "(def pub 1)\n"
           "(def ^:private hidden 2)\n"
           "(defn- phelper [] :ph)\n"
           "(defn caller [] (phelper))\n"))   ; same-ns private use
(spit "clove_nstest_b.clj"
      (str "(ns clove-nstest-b (:require [clove-nstest-a :as na :refer [pub]]))\n"
           "(def saw-ns (str *ns*))\n"        ; *ns* tracks the ns form
           "(def refer-val pub)\n"            ; :refer from a ns form
           "(def alias-val na/pub)\n"
           "(def own-aliases (ns-aliases 'clove-nstest-b))\n"
           "(def denied (try (na/phelper) (catch Exception e :denied)))\n"
           "(def via-var @#'clove-nstest-a/hidden)\n"  ; var access bypasses privacy
           "(def same-ns-priv (na/caller))\n"))
(require 'clove-nstest-b)
(assert= "clove-nstest-b" clove-nstest-b/saw-ns)
(assert= 1 clove-nstest-b/refer-val)
(assert= 1 clove-nstest-b/alias-val)
(assert= '{na clove-nstest-a} clove-nstest-b/own-aliases)
(assert= :denied clove-nstest-b/denied)
(assert= 2 clove-nstest-b/via-var)
(assert= :ph clove-nstest-b/same-ns-priv)
(assert= 'clove-nstest-a (find-ns 'clove-nstest-a))
(assert= nil (find-ns 'no.such.ns))
(assert= true (contains? (set (all-ns)) 'clove-nstest-b))
(assert= ["caller" "pub"] (vec (sort (map str (keys (ns-publics 'clove-nstest-a))))))
(assert= ["caller" "hidden" "phelper" "pub"]
         (vec (sort (map str (keys (ns-interns 'clove-nstest-a))))))
(assert= "user" (str *ns*))                   ; require didn't leak its ns
(assert= 'x.y (create-ns 'x.y))
(assert= 'x.y (find-ns 'x.y))
(sh "rm -f clove_nstest_a.clj clove_nstest_b.clj")

; ── closures created in a loop capture THAT iteration's bindings ──
; VOP_REBIND used to mutate the loop frame's slots in place, so a closure
; (incl. a lazy seq) made in iteration k saw iteration k+1's values.
(defn loop-closure-lazy []
  (loop [xs (vec (range 100)) i 0 acc []]
    (if (= i 3) acc
        (recur (filter #(< % (* 10 (inc i))) xs) (inc i) (conj acc (count xs))))))
(assert= [100 10 10] (loop-closure-lazy))
(defn loop-closure-fns []
  (loop [i 0 fs []]
    (if (= i 3) (mapv (fn [h] (h)) fs)
        (recur (inc i) (conj fs (fn [] i))))))
(assert= [0 1 2] (loop-closure-fns))
(assert= [0 1 2]                      ; top-level loops VM-compile too
         (loop [i 0 fs []]
           (if (= i 3) (mapv (fn [h] (h)) fs)
               (recur (inc i) (conj fs (fn [] i))))))
(assert= 10000                        ; closure-free loops still rebind in place
         (loop [i 0] (if (< i 10000) (recur (inc i)) i)))

; ── docs / source / reader-error QoL ──
(defn- doc-str [sym] (with-out-str (clove/print-doc* sym)))
(assert= true (clojure.string/includes? (doc-str 'map) "lazy sequence"))       ; core docstring
(assert= true (clojure.string/includes? (doc-str 'str/join) "separated"))     ; flat str/ alias doc
(defn docqol-f "My test doc." [x] (* x 2))
(assert= true (clojure.string/includes? (doc-str 'docqol-f) "My test doc."))  ; user docstring
(assert= true (clojure.string/includes?                                        ; source reconstructs
               (with-out-str (clove/print-source* 'docqol-f)) "(* x 2)"))
(assert= true (clojure.string/includes?                                        ; reader errors carry a line
               (ex-message (try (read-string "(def a\n  (let [x 1\n") (catch Exception e e)))
               "(line 3)"))

; ── #! shebang lines are reader comments (Clojure's dispatch comment reader) ──
;; An executable script starts with #!/usr/bin/env clove; the reader must skip
;; that line WITHOUT consuming its newline, so error line numbers stay honest.
(assert= 42 (read-string "#!/usr/bin/env clove\n42"))
(assert= [1 2] (read-string "[1 #! inline comment\n 2]"))   ; comment anywhere, not just line 1
(spit "clove_shebang_test.clj"
      "#!/usr/bin/env clove\n(def sheb-x 7)\n(defn sheb-f [n] (nth [1 2 3] n))\n")
(load-file "clove_shebang_test.clj")
(assert= 7 sheb-x)
(try (sheb-f 99) (catch Exception e nil))
;; line 3, not line 2: the shebang consumed a line but not its terminator
(assert= true (clojure.string/includes? (clove/last-trace*) "clove_shebang_test.clj:3"))
(sh "rm -f clove_shebang_test.clj")

; ── host-interop + numeric-tower gaps found bringing up minijax (2026-09-13) ──
;; Clojure coerces at integer positions (RT.intCast): truncation toward zero.
(assert= 2 (nth [1 2 3] 1.9))
(assert= "ello" (subs "hello" 1.7))
(assert= 1 (nth [1 2 3] 1/2))
;; ...but the JIT/FFI bridge stays strict: a ^long fn must not silently
;; truncate 2.5 and disagree with its interpreted twin (see jit-fib above).

;; real double arrays: (def double-array int-array) used to swallow the point
(let [a (double-array 3)]
  (aset a 0 2.5) (aset a 1 7)                      ; any number widens in
  (assert= [2.5 7.0 0.0] (vec a))
  (assert= 2.5 (aget a 0))
  (assert= 2.5 (a 0))
  (assert= 2.5 (nth a 0))
  (assert= '(2.5 7.0 0.0) (seq a))
  (assert= 3 (alength a))
  (assert= :double-array (type a)))
(assert= [1 2 3] (vec (int-array [1 2 3])))         ; int arrays unchanged
(assert= :int-array (type (int-array 2)))
(assert= [1.5 1.5] (vec (double-array 2 1.5)))

;; keyword-as-fn is RT.get: it must see every collection `get` sees
(assert= 1 (:a (into (sorted-map) [[:a 1] [:b 2]])))
(assert= :a (:a (sorted-set :a)))
(assert= :a (:a #{:a}))
(assert= :dflt (:z {:a 5} :dflt))

;; map literals evaluate in SOURCE order, like Clojure's array-map literals:
;; {:result (f) :values @acc} must run f before reading acc
(let [log (atom []) t (fn [x] (swap! log conj x) x)]
  (assert= {:a 1 :b 2 :c 3} {:a (t 1) :b (t 2) :c (t 3)})
  (assert= [1 2 3] @log))
(let [c (atom {})]
  (assert= {:r :ran :v {:x 1}} {:r (do (swap! c assoc :x 1) :ran) :v @c}))

;; Math/signum: NaN and both zeros pass through unchanged
(assert= [-1.0 1.0 0.0] [(Math/signum -3.0) (Math/signum 2.5) (Math/signum 0.0)])
(assert= true (clove/nan?* (Math/signum ##NaN)))

;; java.util.Random is the JVM's 48-bit LCG, value-for-value
(let [r (java.util.Random. 42)]
  (assert= 0.7275636800328681 (.nextDouble r))
  (assert= 0.6832234717598454 (.nextDouble r))
  (assert= 5694868678511409995 (.nextLong r))
  (assert= 1190043011 (.nextInt r))
  (assert= 8 (.nextInt r 10))
  (assert= true (.nextBoolean r))
  (assert= -0.8761154839986063 (.nextGaussian r))
  (assert= -0.10449443722947346 (.nextGaussian r)))   ; the cached deviate

;; format %g follows Java (keeps trailing zeros), not C (strips them)
(assert= "2.000" (format "%.4g" 2.0))
(assert= "2.00000" (format "%g" 2.0))
(assert= "1.235e+04" (format "%.4g" 12345.678))

;; inc/dec reach past int64, and bigint is idempotent
(assert= 100000000000000000000N (inc (bigint "99999999999999999999")))
(assert= -100000000000000000000N (dec (bigint "-99999999999999999999")))
(assert= 3/2 (inc 1/2))
(assert= 99999999999999999999N (bigint (bigint "99999999999999999999")))

;; java.math.BigDecimal: exact, HALF_UP, JVM-compatible toString
(assert= "0.142857142857142857142857142857"
         (str (.divide (BigDecimal. "1") (BigDecimal. "7") (java.math.MathContext. 30))))
(assert= "0.25" (str (.divide (BigDecimal. "2") (BigDecimal. "8")   ; exact -> preferred scale
                              (java.math.MathContext. 5))))
(assert= "123.4567" (str (.add (BigDecimal. "123.456") (BigDecimal. "0.0007"))))
(assert= "0.0864192" (str (.multiply (BigDecimal. "123.456") (BigDecimal. "0.0007"))))
(assert= "-2.5E+3" (str (.scaleByPowerOfTen (BigDecimal. "-2.5") 3)))  ; sci notation
(assert= "123.4560" (str (.setScale (BigDecimal. "123.456") 4 java.math.RoundingMode/HALF_UP)))
(assert= "1.01" (str (.setScale (BigDecimal. "1.005") 2 java.math.RoundingMode/HALF_UP)))
(assert= 1 (.compareTo (BigDecimal. "1.005") (BigDecimal. "1")))
(assert= 2.5 (double (BigDecimal. "2.5")))

;; BigDecimal is a real number type (CLOVE_BIGDEC), not a tagged map: the core
;; numeric ops, =, hash, compare and the printer all know it
(assert= 3.0M (+ 1.5M 1.5M))
(assert= 3.0M (let [b (BigDecimal. "1.5")] (+ b b)))
(assert= "1.5M" (pr-str (BigDecimal. "1.5")))
(assert= "1.5" (str 1.5M))
(assert= true (decimal? 1.5M))                       ; the literal reads as BigDecimal
(assert= [true false] [(number? 1M) (map? 1M)])
(assert= true (= 1.0M 1.00M))                        ; = is by value, like compareTo
(assert= (hash 1.0M) (hash 1.00M))                   ; ...so hash must agree
(assert= false (= 1M 1))                             ; but categories still differ
(assert= true (== 1M 1))
(assert= 1.25M (+ 1M 1/4))                           ; ratio converts exactly
(assert= 1.5 (+ 1M 0.5))                             ; a double wins
(assert= "1.50M" (pr-str (/ 150M 1E+2M)))            ; preferred scale a.s - b.s
(assert= "3M" (pr-str (/ 6.0M 2.0M)))
(assert= "Non-terminating decimal expansion; no exact representable decimal result."
         (try (/ 1M 3M) (catch Exception e (ex-message e))))
(assert= "Non-terminating decimal expansion; no exact representable decimal result."
         (try (.divide 1M 3M) (catch Exception e (ex-message e))))
(assert= ["3.0M" "1.5M" "0.5M" "0E+3M"]
         (mapv pr-str [(quot 7.5M 2) (rem 7.5M 2) (mod -7.5M 2) (quot 1E+3M 7000M)]))
(assert= '(1/2 0.7 1.5M 2) (sort [2 1.5M 1/2 0.7]))
(assert= "1.01" (format "%.2f" 1.005M))              ; exact HALF_UP, not via double
(assert= "-0.000" (format "%.3f" -8.1E-7M))
(assert= 3/2 (rationalize 1.5M))
(assert= 2 (long 2.7M))
(assert= "1000" (.toPlainString 1E+3M))              ; plain never uses E notation
;; MathContext division rounds once: double rounding gave -0.484498
(assert= "-0.484497" (str (.divide 484299M -999590.3008M (java.math.MathContext. 6))))

;; nextInt(n) rejects the biased last block, as the JVM's int-overflow test
;; does -- missing it desyncs the stream about once per 2^31/n draws
(let [r (java.util.Random. 42)]
  (assert= [117392763 1467211248 102948884]
           [(.nextInt r 1500000000) (.nextInt r 1500000000) (.nextInt r 1500000000)]))

;; an int array refuses a non-integer rather than truncating it; the
;; constructors still coerce, as Clojure's int-array does
(assert= true (clojure.string/includes?
                (try (aset (int-array 2) 0 2.5) (catch Exception e (ex-message e)))
                "argument type mismatch"))
(assert= [1 2] (vec (int-array [1.5 2.7])))

;; map-literal keys that only collide once evaluated are a runtime error
(assert= "Duplicate key: 1" (try (let [x 1] {x 1 1 2}) (catch Exception e (ex-message e))))

; ── var meta carries :doc/:arglists; error traces reach into VM'd bodies ──
(let [m (meta (var docqol-f))]
  (assert= 'docqol-f (:name m))
  (assert= "My test doc." (:doc m))
  (assert= '([x]) (:arglists m)))
(spit "clove_tracetest.clj"
      "(defn tt-f [x]\n  (nth [1 2 3] x))\n(defn tt-g [y]\n  (tt-f (+ y 90)))\n(tt-g 9)\n")
(let [tr (do (try (load-file "clove_tracetest.clj") (catch Exception e nil))
             (clove/last-trace*))]
  ;; frames from a loaded file carry file:line (main-script frames stay bare "line N")
  (assert= true (clojure.string/includes? tr "at (nth ...) clove_tracetest.clj:2"))
  ;; tt-f tail-calls the NATIVE nth: a native does not reuse the caller's frame,
  ;; so (tt-f ...) must still be in the trace (it used to be overwritten)
  (assert= true (clojure.string/includes? tr "at (tt-f ...) clove_tracetest.clj:4"))
  (assert= true (clojure.string/includes? tr "at (tt-g ...) clove_tracetest.clj:5")))
(sh "rm -f clove_tracetest.clj")

; ── QoL round 3: pprint, native arglists, exe-dir ──
(assert= "{:a 1}" (clove/pprint-str* {:a 1} 80))
(let [pp (clove/pprint-str* (vec (range 40)) 40)]
  (assert= true (clojure.string/includes? pp "\n"))     ; wide vector breaks across lines
  (assert= (vec (range 40)) (read-string pp)))          ; and still reads back
(let [pp (clove/pprint-str* {:k (vec (range 30)) :other "x"} 50)]
  (assert= {:k (vec (range 30)) :other "x"} (read-string pp)))
(assert= true (clojure.string/includes? (doc-str 'conj) "[coll x & xs]"))  ; native arglists in doc
(assert= '([map key] [map key not-found]) (:arglists (meta (var get))))
(assert= true (string? (clove/exe-dir*)))

; ── QoL round 4: special-form docs, dir, dbg/#p, named fn printing, pst ──
(assert= true (clojure.string/includes? (doc-str 'if) "Special form"))
(assert= true (clojure.string/includes? (doc-str 'when) "truthy"))
(assert= true (clojure.string/includes? (with-out-str (clove/dir* 'clojure.set)) "union"))
(assert= true (clojure.string/includes? (pr-str (fn [ab cd] ab)) "[ab cd]"))
(defn qol4-named [x] x)
(assert= true (clojure.string/includes? (pr-str qol4-named) "qol4-named"))
(let [out (with-out-str (dbg (* 2 3)))]
  (assert= true (clojure.string/includes? out "(* 2 3) => 6"))
  (assert= true (clojure.string/includes? out "tests.clj")))   ; &form carries the location
(assert= 6 #p (* 2 3))                                          ; reader shorthand evaluates through
(assert= true (fn? pst))

; ── java.time / UUID / boxed-number interop shims ──
(assert= "2025-07-02T23:46:40Z" (str (java.time.Instant/ofEpochMilli 1751500000000)))
(assert= "1970-01-01T00:00:00.123Z" (str (java.time.Instant/ofEpochMilli 123)))
(assert= 1751500000000 (.toEpochMilli (java.time.Instant/ofEpochMilli 1751500000000)))
; Wall clock, NOT the monotonic clock behind now-ms*. Deriving these from
; now-ms* reported machine uptime instead: Instant/now said 1970-01-16 and
; currentTimeMillis returned ~1.4e12 rather than ~1.8e12 (fixed 2026-09-05).
; Asserted as bounds, not exact values, so the test stays deterministic.
(assert= true (> (System/currentTimeMillis) 1750000000000))   ; after 2025-06-21

; compare on strings/keywords/symbols follows Java's String.compareTo: the
; difference of the first differing char, or of the LENGTHS when one is a
; prefix of the other. It returned strcmp's raw value, whose magnitude C does
; not specify -- aarch64 glibc gave 64 for ("b" "a") where x86 gave 1 -- and
; whose prefix case was wrong everywhere, comparing against the NUL: ("a" "aa")
; was 0 - \a = -97 on every platform. Found on Linux/aarch64 by the ides.club
; session; the prefix cases were latent on x86 too.
(assert= -1  (compare "a" "aa"))          ; prefix -> length difference
(assert= 1   (compare "aa" "a"))
(assert= -1  (compare "" "a"))
(assert= 0   (compare "" ""))
(assert= -23 (compare "abc" "abz"))       ; mismatch -> char difference
(assert= 1   (compare "b" "a"))
(assert= -32 (compare "A" "a"))
(assert= -1  (compare :a :aa))            ; keywords and symbols too
(assert= -1  (compare 'a 'aa))
(assert= ["" "a" "aa" "abc" "b"] (vec (sorted-set "b" "a" "aa" "" "abc")))
(assert= "20" (subs (str (java.time.Instant/now)) 0 2))       ; 21st century, not 1970
(let [us (quot (clove/now-us*) 1000)                           ; read first, so ms >= us
      ms (System/currentTimeMillis)]
  (assert= true (and (<= us ms) (< (- ms us) 5000))))         ; one clock, one epoch
; getpid: native, so no require and no FFI (libc.clj also binds it, but that
; needs dlopen and self-skips on Windows). Bounds only -- the value varies.
(assert= true (pos? (clove/getpid)))
(assert= :int (type (clove/getpid)))
(assert= true (= (clove/getpid) (clove/getpid)))               ; stable within a process
(assert= :int (type (clove/getuid)))
(assert= true (>= (clove/getuid) 0))

; The FFI module cache is dlopen'd, so it must not sit at a path shared with
; other users in a world-writable /tmp: anyone could plant a .so there and get
; it executed in this process. It lives in a private 0700 per-user dir, and is
; loaded only when `test -O` says this user owns it. (ls, not stat -c: BSD stat
; takes different flags and CI runs macOS.)
(when clove-test-unix?
(let [d (clove/user-tmp-dir*)]
  (assert= true (str/includes? d (str "clove-" (clove/getuid))))     ; per-user path
  (assert= 0 (:exit (sh (str "test -d " d " && test -O " d))))     ; exists, ours
  (assert= true (str/starts-with? (:out (sh (str "ls -ld " d))) "drwx------")))
) ; end when-unix

; System/exit really exits, with the given status, and stops execution. Was a
; no-op stub: it returned nil and the script ran on, so `cmd || echo failed`
; never fired. Needs a subprocess -- calling it here would end this run --
; so it is unix-gated like the other exe-spawning sections: the binary is
; clove.exe on Windows, and the temp path must not be an absolute POSIX one
; (a mingw build resolves /tmp against the current drive root).
(when clove-test-unix?
(let [exe (str (clove/exe-dir*) "/clove")
      f   (str (or (System/getenv "TMPDIR") "/tmp") "/clove-exit-" (clove/getpid) ".clj")]
  (spit f "(println \"before\")(System/exit 3)(println \"after\")")
  (let [r (sh (str exe " " f))]
    (assert= 3 (:exit r))
    (assert= "before" (str/trim (:out r))))                  ; did not run on
  (spit f "(System/exit 0)")
  (assert= 0 (:exit (sh (str exe " " f))))
  (spit f "(+ 1 1)")
  (assert= 0 (:exit (sh (str exe " " f))))                   ; no exit call -> 0
  (sh (str "rm -f " f)))
) ; end when-unix

; ── TUI natives: raw-mode* / read-key* / term-size* ──
; term-size* is portable: a real ioctl when there is a tty, [24 80] otherwise.
(let [sz (clove/term-size*)]
  (assert= 2 (count sz))
  (assert= :int (type (first sz)))
  (assert= true (and (pos? (first sz)) (pos? (second sz)))))

(when clove-test-unix?
; read-key* reads fd 0 with read()/select(), which do not require a tty -- so
; these drive it from a pipe, with no pty and no sleeps to go flaky. Escape
; sequences must arrive whole, a lone ESC must fall out of the 30ms window,
; and multi-byte UTF-8 must be gathered into ONE character (count 1, not 2).
(let [exe (str (clove/exe-dir*) "/clove")
      f   (str "/tmp/clove-key-" (clove/getpid) ".clj")
      run (fn [in] (str/trim (:out (sh (str "printf '" in "' | " exe " " f)))))]
  (spit f "(println (str/join \",\" (map int (seq (clove/read-key*)))))")
  (assert= "27,91,65"           (run "\\033[A"))        ; Up arrow: whole CSI
  (assert= "113"                (run "q"))               ; plain key
  (assert= "27"                 (run "\\033"))          ; lone Esc, not a prefix
  (assert= "233"                (run "\\303\\251"))    ; é: one char, not two bytes
  (assert= "27,91,49,59,53,65"  (run "\\033[1;5A"))     ; CSI with parameters
  (spit f "(prn (clove/read-key*))")
  (assert= "nil" (run ""))                               ; EOF
  ; raw-mode* declines when stdin is not a tty, rather than erroring
  (spit f "(prn (clove/raw-mode* true))")
  (assert= "false" (str/trim (:out (sh (str exe " " f " < /dev/null")))))
  (sh (str "rm -f " f)))
) ; end when-unix

; `clove test` discovery: recursive, sorted, skips vendor/target/hidden dirs.
; Uses the native clove/list-dir* (nil for a non-dir, [] -- truthy -- for an
; empty one), so it needs no FFI. Exercised against a temp tree.
; Unix-gated: builds the tree with mkdir -p / rm -rf, and an absolute POSIX
; temp path is meaningless to a mingw build. find-test-files itself is portable.
(load-file "test.clj")   ; explicit: otherwise bound only via the clojure.test
                         ; shim required far above, which is cached/idempotent
(when clove-test-unix?
(let [root (str (or (System/getenv "TMPDIR") "/tmp") "/clove-disc-" (clove/getpid))]
  (sh (str "rm -rf " root "; mkdir -p " root "/test/sub " root "/vendor " root "/.hid"))
  (spit (str root "/a_test.clj") "")
  (spit (str root "/test/sub/b_test.cljc") "")
  (spit (str root "/vendor/skip_test.clj") "")            ; skipped dir
  (spit (str root "/.hid/skip_test.clj") "")              ; hidden dir
  (spit (str root "/notatest.clj") "")                    ; wrong suffix
  (assert= ["a_test.clj" "test/sub/b_test.cljc"]
           (mapv #(subs % (inc (count root)))
                 (clove/find-test-files root)))
  (sh (str "rm -rf " root)))
) ; end when-unix
(assert= "2025-07-02T23:46:40Z"
         (.format java.time.format.DateTimeFormatter/ISO_INSTANT
                  (java.time.Instant/ofEpochMilli 1751500000000)))
(assert= true (some? (re-matches #"[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}"
                                 (str (random-uuid)))))          ; real v4, not the zeros stub
(assert= false (= (random-uuid) (random-uuid)))
;; #inst / #uuid tagged literals read as values (were unreadable)
(assert= 1577836800000 (inst-ms #inst "2020-01-01"))
(assert= -1 (inst-ms #inst "1969-12-31T23:59:59.999Z"))
(assert= "#inst \"2020-01-01T09:20:30.500-00:00\"" (pr-str #inst "2020-01-01T10:20:30.5+01:00"))
(assert= true (= #inst "2020" #inst "2020-01-01T00:00:00Z"))
(assert= [true true false] [(inst? #inst "2020") (inst? (java.util.Date. 5)) (inst? "2020")])
(assert= "#uuid \"00000000-0000-0000-0000-00000000000a\"" (pr-str #uuid "00000000-0000-0000-0000-00000000000A"))
(assert= "00000000-0000-0000-0000-00000000000a" (str #uuid "00000000-0000-0000-0000-00000000000A"))
(assert= [true true false] [(uuid? (random-uuid)) (uuid? #uuid "00000000-0000-0000-0000-000000000001") (uuid? "x")])
(assert= [nil #uuid "00000000-0000-0000-0000-000000000001"]
         [(parse-uuid "x") (parse-uuid "00000000-0000-0000-0000-000000000001")])
(assert= 1577836800000 (inst-ms (:t (read-string "{:t #inst \"2020-01-01\"}"))))   ; data, not code
(assert= [2] (read-string "[#?(:cljs #js {:a 1} :clj 2)]"))   ; skipped branch: unknown tag tolerated
;; var metadata: def keeps name metadata (evaluated), defn its attr-map; redef resets
(def ^{:foo 2 :test (fn [] nil)} t-vm-y 2)
(assert= [2 true :ok] [(:foo (meta #'t-vm-y)) (fn? (:test (meta #'t-vm-y))) (test #'t-vm-y)])
(def t-vm-y 3)
(assert= false (contains? (meta #'t-vm-y) :foo))
(defn ^:bar t-vm-z "doc" {:baz 3} [] 1)
(assert= {:bar true :baz 3 :doc "doc"} (select-keys (meta #'t-vm-z) [:bar :baz :doc]))
(def ^String t-vm-s "x")
(assert= 'String (:tag (meta #'t-vm-s)))                 ; type hints stay symbols
(alter-meta! #'t-vm-s assoc :k 1)
(assert= 1 (:k (meta #'t-vm-s)))
(reset-meta! #'t-vm-s {:only 1})
(assert= [1 false] [(:only (meta #'t-vm-s)) (contains? (meta #'t-vm-s) :k)])
;; an instance's own method beats a global .method host shim (.write is one)
(defn t-write [w] (.write w "x"))
(assert= ["w:x" "w:x"] (let [w (reify java.io.Writer (write [this s] (str "w:" s)))] [(.write w "x") (t-write w)]))
;; munge / namespace-munge / demunge, bytes?, supers, bean
(assert= ["a_b_QMARK__BANG_.c" 'a_b "a_b.c_d" "a-b?!"]
         [(munge "a-b?!.c") (munge 'a-b) (namespace-munge "a-b.c-d") (demunge "a_b_QMARK__BANG_")])
(assert= [true false "[-56 127 -1]"] [(bytes? (byte-array 1)) (bytes? (int-array 1)) (pr-str (vec (byte-array [200 -129 255])))])
(deftype TSupers [a b] java.io.Closeable)
(assert= [#{:java.io.Closeable} nil] [(supers TSupers) (supers :t-no-such-type)])
(assert= {:class :TSupers :a 1 :b 2} (bean (->TSupers 1 2)))
;; proxy builds a working object (was an inert atom): methods get the implicit `this`
(assert= ["hi" "hello hi" "hello bob" 42 7]
         (let [x (proxy [Object] [] (toString [] "hi")
                   (greet ([] (str "hello " this)) ([n] (str "hello " n))))
               d (proxy [clojure.lang.IDeref] [] (deref [] 42))
               tl (proxy [ThreadLocal] [] (initialValue [] 7))]
           [(str x) (.greet x) (.greet x "bob") @d (.get tl)]))
(assert= true (boolean (re-find #"No reader function for tag foo"
                                (try (read-string "#foo 1") (catch Exception e (ex-message e))))))
(assert= true (boolean (re-find #"Unrecognized date/time"
                                (try (read-string "#inst \"2020-13-01\"") (catch Exception e (ex-message e))))))
(assert= 12345678901234567890123456N (bigint "12345678901234567890123456"))  ; parses strings
(assert= 42 (Long/valueOf "42"))
(assert= "2a" (Integer/toHexString 42))
(assert= true (.isInfinite ##Inf))
(assert= false (.isInfinite 1.5))
(assert= true (.isNaN ##NaN))
(let [buf (char-array 5)]
  (.getChars "hello" 1 4 buf 0)                                  ; copy "ell" into buf[0..3)
  (assert= "ell" (String. buf 0 3)))
(assert= :boolean java.lang.Boolean)                             ; class keys resolve for (extend ...)
(assert= :Instant java.time.Instant)

; ── codepoint-indexed strings (storage stays UTF-8 bytes) ──
(let [s "héllo → ∞"]
  (assert= 9 (count s))                       ; codepoints, not bytes (13)
  (assert= \é (nth s 1))
  (assert= \→ (nth s 6))
  (assert= \é (get s 1))
  (assert= "héllo" (subs s 0 5))
  (assert= "→ ∞" (subs s 6))
  (assert= 6 (str/index-of s "→"))            ; index agrees with subs
  (assert= "→ ∞" (subs s (str/index-of s "→")))
  (assert= 3 (str/last-index-of s "l"))
  (assert= "∞ → olléh" (str/reverse s))
  (assert= [\h \é \l] (vec (take 3 s)))
  (assert= \∞ (last s))
  (assert= 9 (.length s))
  (assert= \é (.charAt s 1)))
(let [s "𝄞clef"]                              ; astral plane: 1 char, not 2 (JVM counts UTF-16 units)
  (assert= 5 (count s))
  (assert= \𝄞 (first s))
  (assert= "clef" (subs s 1))
  (assert= \𝄞 (read-string (pr-str \𝄞))))     ; 4-byte chars survive print/read
(assert= 11 (count "plain ascii"))            ; ASCII fast path intact
(assert= \a (nth "plain ascii" 6))
(assert= 2 (count (str \é \𝄞)))               ; str of wide chars re-encodes correctly

; ── codepoint-aware regex ──
(assert= '("h" "é" "ā") (re-seq #"." "héā"))            ; . = one codepoint
(assert= ["hél" "é"] (re-find #"h(.)l" "héllo"))        ; group captures a whole char
(assert= "ééé" (re-matches #"é+" "ééé"))                ; quantifier binds the full literal
(assert= '("é" "ā" "→") (re-seq #"[éā→]" "a é b ā c →")) ; unicode class members
(assert= "λ" (re-find #"[α-ω]+" "abc λόγος xyz"))        ; unicode range (ό = U+03CC is outside)
(assert= '("a" "b") (re-seq #"[^é]" "aéb"))              ; negated class consumes codepoints
(assert= ["h" "é" "l" "l" "o"] (str/split "héllo" #"")) ; empty split → per char
(assert= "*****" (str/replace "héllo" #"." "*"))
(assert= "𝄞𝄞" (re-find #"𝄞+" "𝄞𝄞x"))                    ; astral literal + quantifier
(assert= '("1" "22" "333") (re-seq #"\d+" "a1 b22 c333")) ; ASCII path untouched

; ── REPL-survival round: value-naming errors, capped lazy print, trace-vars ──
(assert= true (clojure.string/includes?
               (ex-message (try (+ 1 :kw) (catch Exception e e))) ":kw"))
(assert= true (clojure.string/includes?
               (ex-message (try (inc "41") (catch Exception e e))) "\"41\""))
(def *print-length* 3)
(assert= "(0 1 2 ...)" (pr-str (range)))          ; infinite seq prints capped, not forever
(assert= "(0 1 2 ...)" (pr-str (iterate inc 0)))
(def *print-length* nil)
(defn traced-fact [n] (if (zero? n) 1 (* n (traced-fact (dec n)))))
(trace-vars traced-fact)
(let [out (with-out-str (assert= 6 (traced-fact 3)))]
  (assert= true (clojure.string/includes? out "TRACE (traced-fact 3)"))
  (assert= true (clojure.string/includes? out "|  |  (traced-fact 1)"))  ; depth indent
  (assert= true (clojure.string/includes? out "=> 6")))
(untrace-vars traced-fact)
(assert= "" (with-out-str (traced-fact 3)))        ; untraced: silent again
(assert= true (fn? vendor!))                       ; vendor! callable from the REPL

; ── ecosystem-sweep round: #^ metadata, regex escape pairs, new, with-open ──
(clove/eval-forms* "(ns #^{:author \"a\"} sweep.metans2) (def in-ns-val 7)")
(assert= true (some? (find-ns 'sweep.metans2)))       ; ns registers despite name meta
(assert= 7 sweep.metans2/in-ns-val)
(assert= "aQb" (str/replace "a\\b" #"\\" "Q"))       ; #"\\" = one literal backslash...
(assert= "Q" (str/replace "\\\\" #"\\\\" "Q"))      ; ...#"\\\\" = two (escape PAIRS)
(assert= "x" (re-find #"\"|x" "axb"))                 ; \" inside a pattern
(assert= "ok" (str (new StringBuilder) "ok"))         ; (new Cls args*) sugar
(assert= 3 (with-open [r {:clove/type :NopCloseable}] 3))  ; with-open runs + closes
(in-ns 'user)

; ── prim_sort GC pinning: sorting a MAP's entries with an allocating
;    comparator used to crash — the entry chain was reachable only through a
;    dead local while the elements sat in a malloc'd array the GC can't see
(assert= 26 (count (sort-by val > (frequencies
                                   (apply str (repeat 200 "abcdefghijklmnopqrstuvwxyz"))))))
(assert= [\a \b \c] (map key (take 3 (sort-by key (frequencies "cabcabcab")))))

; ── library bring-up round (core.match / markdown-clj / meander) ──
;; metadata in binding positions binds the symbol (core.match's ocr- bindings)
(assert= 5 (let [^{:tag :x} mb 5] mb))
(assert= 7 (loop [^{:m 1} lb 7] lb))
(assert= [3 4] (let [[^{:m 1} da ^{:m 2} db] [3 4]] [da db]))
;; declare never clobbers a bound var (core.match forward-declares after defn)
(defn decl-victim [] :alive)
(declare decl-victim)
(assert= :alive (decl-victim))
;; deftype methods: quasiquote templates aren't macroexpanded/field-rewritten,
;; but unquote payloads are; quoted forms stay quoted
(defprotocol QQP (qq-emit [this]) (qq-quote [this]))
(defrecord QQR [bindings]
  QQP
  (qq-emit [this] `(let [~@bindings] :body))
  (qq-quote [this] 'bindings))
(assert= '(clojure.core/let [q 5] :body) (qq-emit (QQR. '(q 5))))
(assert= 'bindings (qq-quote (QQR. :whatever)))
;; keys/vals accept sequences of map entries (Clojure parity; meander needs it)
(assert= [1 2] (vec (sort (vals (sort-by key {:a 1 :b 2})))))
(assert= [:a :b] (vec (sort (keys (seq {:a 1 :b 2})))))
;; syntax-quote resolves ALIAS-qualified symbols to the full ns
(clove/eval-forms* "(ns sq.provider) (defn pfn [] :from-provider)
(ns sq.consumer (:require [sq.provider :as sqp]))
(defmacro emit-call [] `(sqp/pfn))" "sqtest")
(in-ns 'user)
(assert= 'sq.provider/pfn (first (macroexpand-1 '(sq.consumer/emit-call))))
(assert= :from-provider (eval (list 'sq.consumer/emit-call)))
;; macroexpand (full) exists
(assert= '(if (not true) 1 2) (macroexpand '(if-not true 1 2)))
;; line-reader shims: BufferedReader./.readLine/line-seq over strings
(let [r (java.io.BufferedReader. (StringReader. "a\nb\nc"))]
  (assert= "a" (.readLine r))
  (assert= ["b" "c"] (vec (line-seq r)))
  (assert= nil (.readLine r)))
(assert= 3 (with-open [r (java.io.BufferedReader. (StringReader. "x\ny\nz"))]
             (count (line-seq r))))

;; PLAN item 26 (closed 2026-07-09): macros whose expansions are built from
;; LAZY seq compositions. Historically (0ac1817) a lazy seq in form position
;; dropped its args ((cons '+ (concat lazy ...)) => 0) and lazy reify-style
;; splices threw arity errors. Fixed en route (lazy-as-form + VM bughunt);
;; these assertions pin every shape so it can't regress silently.
;; expansion IS a lazy seq (cons onto concat) — the silent-0 shape
(defmacro i26-sum [& xs]
  (cons '+ (concat (map (fn [x] (* 2 x)) xs) '(1000))))
(assert= 1012 (i26-sum 1 2 3))
;; ~@ splice across chunk boundaries (>32 elements)
(defmacro i26-big [& xs] `(+ ~@(map (fn [x] `(inc ~x)) xs)))
(assert= (+ (reduce + (range 100)) 100) (eval (cons 'i26-big (range 100))))
;; lazy mapcat splice inside a VM-compiled fn, call site evaluated repeatedly
(defmacro i26-pairs [& xs]
  `(vector ~@(mapcat (fn [x] [`(quote ~x) `(str '~x)]) xs)))
(defn i26-use-pairs [] (i26-pairs a b c))
(dotimes [_ 3] (assert= '[a "a" b "b" c "c"] (i26-use-pairs)))
;; splice-side effects realize exactly once despite repeated call-site eval
(def i26-count (atom 0))
(defmacro i26-counted [& xs]
  `(list ~@(map (fn [x] (swap! i26-count inc) x) xs)))
(defn i26-caller [] (i26-counted 10 20 30))
(dotimes [_ 5] (assert= '(10 20 30) (i26-caller)))
(assert= 3 @i26-count)
;; the original reproducer: reify-shaped defmethod generation via lazy splice
(defmulti i26-area (fn [s] (type s)))
(defmacro i26-reify [& clauses]
  (let [t (keyword (str (gensym)))
        impls (filter list? clauses)]
    `(do ~@(map (fn [[m params & body]]
                  `(defmethod ~m ~t ~(vec params) ~@body))
                impls)
         {:clove/type ~t})))
(def i26-a (i26-reify (i26-area [s] 25)))
(def i26-b (i26-reify (i26-area [s] 49)))
(assert= 25 (i26-area i26-a))
(assert= 49 (i26-area i26-b))
;; macro-defining-macro through a lazy splice
(defmacro i26-getters [rec & fields]
  `(do ~@(map (fn [f]
                `(defmacro ~(symbol (str rec "-" f)) [m#]
                   (list 'get m# ~(keyword (str f)))))
              fields)))
(i26-getters i26pt x y z)
(assert= 1 (i26pt-x {:x 1 :y 2 :z 3}))
(assert= 3 (i26pt-z {:x 1 :y 2 :z 3}))
;; lazy splice building fn PARAMS (the arity-error symptom class)
(defmacro i26-defn-n [name n & body]
  (let [params (map (fn [i] (symbol (str "i26a" i))) (range n))]
    `(defn ~name [~@params] ~@body)))
(i26-defn-n i26-add35 35 (+ i26a0 i26a34))
(assert= 36 (apply i26-add35 (map inc (range 35))))

;; ── specter bring-up round (2026-08-27): six interpreter fixes ──
;; top-level (do ...) evaluates subforms one at a time (JVM semantics): a
;; macro defined by an earlier subform expands at a later one. Compiled as one
;; chunk, the use site's ARGS were compiled as evaluations before the defmacro
;; ran (specter's #?(:clj (do (defmacro defmacroalias ..) (defmacroalias ..))))
(do (defmacro s50-twice [x] `(* 2 ~x))
    (def s50-twice-val (s50-twice 21)))
(assert= 42 s50-twice-val)
;; macro alias through a Var: (def alias (var m)) + :macro meta (defmacroalias)
(defmacro s50-m1 [x] `(inc ~x))
(def s50-m2 (var s50-m1))
(alter-meta! (var s50-m2) merge {:macro true})
(assert= 4 (s50-m2 3))
(assert= '(clojure.core/inc 3) (macroexpand-1 '(s50-m2 3)))
(defn s50-in-fn [] (s50-m2 10))          ; VM-compiled body path
(assert= 11 (s50-in-fn))
;; :bb reader-conditional feature: priority clove > bb > default > clj
(assert= :bb #?(:bb :bb :clj :clj))
(assert= :bb #?(:clj :clj :bb :bb))
(assert= :bb #?(:bb :bb :default :d))
(assert= [1 2 3] [1 #?@(:bb [2 3])])
;; the empty vector is a singleton, like PersistentVector/EMPTY — specter's
;; terminal* tests (identical? vals [])
(assert= true (identical? [] (vector)))
(assert= true (identical? [] (empty [1 2])))
(assert= true (identical? [] (persistent! (transient []))))
(assert= true (identical? [] (pop [1])))
(assert= true (identical? [] (vec ())))
(assert= {:a 1} (meta (persistent! (transient (with-meta [] {:a 1})))))
(assert= nil (meta []))
(assert= [1 2] (conj (conj [] 1) 2))
;; fn bodies whose list spine ends in a lazy seq (macro-built via cons/drop)
;; evaluated to nil — the clause walker stepped raw cons tails
(def s50-f (eval (list 'fn (cons '[x] (drop 0 (list '(+ x 1)))))))
(assert= 6 (s50-f 5))
(def s50-f2 (eval (list 'fn (cons '[x] (drop 0 (list 1))) (cons '[x y] (drop 0 (list 2))))))
(assert= [1 2] [(s50-f2 0) (s50-f2 0 0)])
;; reify: same-name clauses become ONE multi-arity fn (a hash-map kept the
;; last); reduce/into/transduce honor a reify's IReduce; count sees Counted
(def s50-r (reify clojure.lang.IReduce
             (reduce [this f] (clojure.core/reduce f [1 2 3]))
             (reduce [this f init] (clojure.core/reduce f init [1 2 3]))))
(assert= 6 (clojure.core/reduce + s50-r))
(assert= 16 (clojure.core/reduce + 10 s50-r))
(assert= [1 2 3] (into [] s50-r))
(assert= 9 (transduce (map inc) + 0 s50-r))
(assert= 42 (count (reify clojure.lang.Counted (count [this] 42))))
;; host class names specter's extend-protocol clauses dispatch on
(assert= true (isa? (type [1]) java.util.List))
(assert= true (isa? (type (list 1)) java.util.List))
(assert= false (isa? (type #{1}) java.util.List))
(assert= true (isa? (type #{1}) java.util.Set))
(assert= :sorted-map clojure.lang.PersistentTreeMap)
(assert= true (isa? (type (sorted-map)) clojure.lang.IPersistentMap))
(assert= :transient-vector (type (transient [])))
(defrecord S50Rec [a])
(assert= true (isa? (type (->S50Rec 1)) clojure.lang.IRecord))
(assert= false (isa? (type {:a 1}) clojure.lang.IRecord))
(assert= true (instance? clojure.lang.Cons (list 1 2)))

;; macros expand under the namespace the form was WRITTEN in (JVM: definition-
;; time expansion), not the caller's: clove expands lazily at first call, so
;; a macro reading *ns* / (ns-aliases *ns*) inside a library fn called from
;; user saw `user` (meander's alias-qualified operator symbols). *ns* is
;; restored afterwards, including when the expansion throws (ErrFrame).
(spit "clove_s50_nslib.clj" "(ns s50ns.lib (:require [clojure.string :as s50str]))
(defmacro s50-ns-now [] (list 'quote *ns*))
(defmacro s50-alias-of [a] (list 'quote (get (ns-aliases *ns*) a)))
(defn s50-ns-probe [] (s50-ns-now))
(defn s50-alias-probe [] (s50-alias-of s50str))
(defmacro s50-boom [] (throw (ex-info \"boom\" {})))
(defn s50-boom-fn [] (s50-boom))")
(load-file "clove_s50_nslib.clj")
(assert= 'user *ns*)
(assert= 's50ns.lib (s50ns.lib/s50-ns-probe))
(assert= 'clojure.string (s50ns.lib/s50-alias-probe))
(assert= 'user *ns*)
(assert= "boom" (try (s50ns.lib/s50-boom-fn) (catch Exception e (ex-message e))))
(assert= 'user *ns*)
(sh "rm -f clove_s50_nslib.clj")

; ── int64 overflow: + - * inc dec throw "long overflow" (they used to wrap
;    silently); +' -' *' promote; unchecked-* are the ones that wrap ──
(defn ovf-msg [f] (try (f) :no-throw (catch ArithmeticException e (ex-message e))))
(assert= "long overflow" (ovf-msg #(* 4611686018427387904 4)))
(assert= "long overflow" (ovf-msg #(+ 9223372036854775807 1)))
(assert= "long overflow" (ovf-msg #(- -9223372036854775808 1)))
(assert= "long overflow" (ovf-msg #(- -9223372036854775808)))
(assert= "long overflow" (ovf-msg #(inc 9223372036854775807)))
(assert= "long overflow" (ovf-msg #(dec -9223372036854775808)))
(assert= "long overflow" (ovf-msg #(reduce * (range 1 30))))
(assert= "long overflow" (ovf-msg #(+ 1 2 9223372036854775807)))
(assert= 9223372036854775807 (+ 9223372036854775806 1))          ; the edge itself is fine
(assert= -9223372036854775808 (- -9223372036854775807 1))
(assert= -9223372036854775808 (* -4611686018427387904 2))
(assert= 18446744073709551616N (*' 4611686018427387904 4))
(assert= 9223372036854775808N (inc' 9223372036854775807))
(assert= 109223372036854775807N (+ 9223372036854775807 100000000000000000000N))  ; a bigint operand: exact path
;; BigInt is sticky (clojure.lang.BigInt contagion): pr-str, since = can't see it
(assert= "[1N 0N -1N 2N 2N 0N 0N]" (pr-str [1N 0N (- 1N) (+ 1N 1) (inc 1N) (dec 1N) (* 0 1N)]))
(assert= "8841761993739701954543616000000N" (pr-str (reduce * 1N (range 1 30))))
(assert= "9223372036854775807N" (pr-str (- (+' 9223372036854775807 1) 1)))  ; no demotion
(assert= "[1N 2N 2 1N 2N 1/2]" (pr-str [(+ 1/2 1/2) (/ 4N 2) (/ 4 2) (/ 1N) (/ 1/2) (/ 1N 2)]))
(assert= true (ratio? (/ 1N 3)))                                ; (/ 1N) above is not 1/1
(assert= "[3N 1N 1N 2N]" (pr-str [(quot 7N 2) (rem 7N 2) (mod -7N 2) (quot 6 3N)]))
(assert= "[5N 2N 2N 2N 1000000000000000000000000000000N]"
         (pr-str [(bigint 5) (bigint 2.7) (bigint 2.7M) (rationalize 2.0) (bigint 1e30)]))
(assert= "3N" (pr-str (read-string "3N")))
(assert= "5" (str 5N))
;; ...but Long and BigInt are one category for =, hash, and integer positions
(assert= true (= 1 1N))
(assert= (hash 1) (hash 1N))
(assert= (hash -9223372036854775808) (hash (+ -9223372036854775808 0N)))   ; Long/MIN_VALUE edge
(assert= :a (get {1 :a} 1N))
(assert= 1 (count (hash-set 1 1N)))
(assert= [false true] [(int? 1N) (integer? 1N)])
(assert= [20 20 20 [1 :x]] [(nth [10 20] 1N) ([10 20] 1N) (get [10 20] 1N) (assoc [1 2] 1N :x)])
(assert= "5" (pr-str (long 5N)))
(assert= [true true] [(zero? 0N) (even? 2N)])
(assert= [1N 2N 3N] (sort (fn [a b] (- a b)) [3N 1N 2N]))  ; BigInt comparator results
(assert= [1 2 3] (sort (fn [a b] (- a b)) [3 1 2]))
(assert= [-5000000000 1 5000000000]                      ; comparator results past 32 bits
         (sort (fn [a b] (- a b)) [5000000000 1 -5000000000]))
(assert= 9.223372036854776E18 (+ 9223372036854775807 1.0))
(assert= 0 (unchecked-multiply 4611686018427387904 4))
(assert= -9223372036854775808 (unchecked-add 9223372036854775807 1))
(assert= 9223372036854775807 (unchecked-subtract -9223372036854775808 1))
(assert= -9223372036854775808 (unchecked-inc 9223372036854775807))
(assert= 9223372036854775807 (unchecked-dec -9223372036854775808))
(assert= -9223372036854775808 (unchecked-negate -9223372036854775808))
(assert= -9223372036854775808 (unchecked-add-int 9223372036854775807 1))

; ── typed catch: the first clause whose class the exception IS-A handles it;
;    no clause matching rethrows. (catch used to ignore the class: the first
;    clause took everything.) ──
(assert= :right (try (throw (ex-info "x" {})) (catch ArithmeticException e :wrong) (catch Exception e :right)))
(assert= :outer (try (try (throw (ex-info "x" {})) (catch ArithmeticException e :inner))
                     (catch Exception e :outer)))
(assert= {:k 1} (try (throw (ex-info "x" {:k 1})) (catch clojure.lang.ExceptionInfo e (ex-data e))))
(assert= :right (try (throw (ex-info "x" {})) (catch IllegalStateException e :wrong) (catch RuntimeException e :right)))
(assert= :right (try (/ 1 0) (catch clojure.lang.ExceptionInfo e :wrong) (catch ArithmeticException e :right)))
(assert= :right (try (/ 1 0) (catch IllegalArgumentException e :wrong) (catch Throwable e :right)))
(assert= :right (try (nth [1] 5) (catch ArithmeticException e :wrong) (catch IndexOutOfBoundsException e :right)))
(assert= "boo" (try (throw (IllegalArgumentException. "boo"))
                    (catch IllegalStateException e :wrong)
                    (catch IllegalArgumentException e (ex-message e))))
(assert= :right (try (throw (NumberFormatException. "n")) (catch IllegalArgumentException e :right)))  ; subclass
(assert= :right (try (throw (Exception. "plain")) (catch RuntimeException e :wrong) (catch Exception e :right)))
(assert= :right (try (throw (java.lang.IllegalStateException. "q")) (catch java.lang.IllegalStateException e :right)))
;; AssertionError is an Error, not an Exception -- as on the JVM
(assert= :right (try (assert false) (catch Exception e :wrong) (catch AssertionError e :right)))
(assert= :right (try (try (assert false) (catch Exception e :wrong)) (catch Throwable e :right)))
;; an UNTYPED interpreter error still takes any clause that is not provably wrong
(assert= :permissive (try (undefined-fn-xyz 1) (catch NumberFormatException e :permissive)))
(assert= :right (try (+ 1 nil) (catch clojure.lang.ExceptionInfo e :wrong) (catch Exception e :right)))
(assert= :right (try (throw :a-keyword) (catch clojure.lang.ExceptionInfo e :wrong) (catch Exception e :right)))
;; the class survives a rethrow and a trip through finally -- even when the
;; finally body throws and catches an error of its own
(assert= :typed (try (try (/ 1 0) (catch Exception e (throw e))) (catch ArithmeticException e :typed)))
(assert= {:k 1} (try (try (throw (ex-info "x" {:k 1}))
                          (catch ArithmeticException e :inner)
                          (finally (try (/ 1 0) (catch Exception _ nil))))
                     (catch Exception e (ex-data e))))
(assert= "Divide by zero" (try (try (/ 1 0)
                                    (catch IllegalStateException e :inner)
                                    (finally (try (throw (ex-info "y" {})) (catch Exception _ nil))))
                               (catch ArithmeticException e (ex-message e))))
(let [log (atom [])]
  (assert= :outer (try (try (throw (ex-info "x" {}))
                            (catch ArithmeticException e :inner)
                            (finally (swap! log conj :fin)))
                       (catch Exception e :outer)))
  (assert= [:fin] @log))
;; class / instance? see the recorded class; an ex-info is still a map
(let [e (ex-info "m" {:a 1})]
  (assert= [true true true true false]
           [(instance? clojure.lang.ExceptionInfo e) (instance? Exception e) (instance? Throwable e)
            (instance? RuntimeException e) (instance? Error e)])
  (assert= clojure.lang.ExceptionInfo (class e))
  (assert= true (map? e)))
(assert= ArithmeticException (class (try (/ 1 0) (catch Exception e e))))
(assert= [true false] (let [e (IllegalArgumentException. "x")]
                        [(instance? IllegalArgumentException e) (instance? clojure.lang.ExceptionInfo e)]))
;; Integer/parseInt and friends THROW on junk (they returned nil); parse-long is the nil one
(assert= "For input string: \"zz\"" (try (Integer/parseInt "zz") (catch NumberFormatException e (ex-message e))))
(assert= :nfe (try (Long/parseLong "") (catch NumberFormatException e :nfe)))
(assert= :nfe (try (Double/parseDouble "x") (catch NumberFormatException e :nfe)))
(assert= [42 1.5 nil] [(Integer/parseInt "42") (Double/parseDouble "1.5") (parse-long "zz")])
(assert= :iae (try (case 3 1 :one) (catch IllegalArgumentException e :iae)))
(when clove-test-coro?
  (assert= "f" (try @(future (throw (IllegalStateException. "f")))
                    (catch IllegalStateException e :wrong)
                    (catch java.util.concurrent.ExecutionException e (ex-message (ex-cause e))))))

; ── printing bigints/decimals: print/println/pr carry the N/M suffix, str of a
;    bare number drops it (toString), and str of a COLLECTION prints its
;    contents readably -- all as Clojure does ──
(let [b 100000000000000000000N]
  (assert= "100000000000000000000" (str b))
  (assert= "100000000000000000000N" (pr-str b))
  (assert= "100000000000000000000N 1.50M" (print-str b 1.50M))
  (assert= "100000000000000000000N\n" (with-out-str (println b)))
  (assert= "1.50M" (with-out-str (print 1.50M)))
  (assert= "1.50" (str 1.50M))
  (assert= "[100000000000000000000N \"a\" \\c]" (str [b "a" \c]))
  (assert= "100000000000000000000|1.5" (format "%s|%s" b 1.5M))
  (assert= "100000000000000000000,1.5,s" (clojure.string/join "," [b 1.5M "s"])))
(assert= "[1 \"b\"]" (str [1 "b"]))
(assert= "{:a \"x\"}" (str {:a "x"}))
(assert= "#{\"a\"}" (str #{"a"}))
(assert= "(\"a\" 1)" (str (list "a" 1)))
(assert= "a[\"b\"]:kc" (str "a" ["b"] :k \c))
(assert= "[a b]\n" (with-out-str (println ["a" "b"])))            ; print stays raw at depth
(assert= "x [a]" (print-str "x" ["a"]))
(assert= "custom" (str (reify Object (toString [_] "custom"))))    ; toString dispatch intact
(assert= "abc" (str (StringBuilder. "abc")))

; ── `clove -e A -e B`: a repeated -e separates expressions ──
(when clove-test-unix?
  (let [exe (str (clove/exe-dir*) "/clove")]
    (assert= "3" (str/trim (:out (sh (str exe " -e '(def a 1)' -e '(+ a 2)'")))))))


; ── found by fuzz/fuzz.sh (differential vs babashka) on its first runs ──
;; subvec checks its bounds (it silently clamped)
(assert= :oob (try (subvec [1 2] 2 5) (catch IndexOutOfBoundsException e :oob)))
(assert= :oob (try (subvec [1 2] 2 1) (catch IndexOutOfBoundsException e :oob)))
(assert= :oob (try (subvec [1 2] 3) (catch IndexOutOfBoundsException e :oob)))
(assert= [[2 3] [] [1]] [(subvec [1 2 3] 1) (subvec [1 2] 2 2) (subvec [1 2] 0 1)])
;; ratio -> double is Java's Ratio.doubleValue: 16 significant digits, then nearest double
(assert= "409092.18749999994" (str (/ 1.5 (/ 8 2181825))))
(assert= "0.15652173913043482" (str (/ (/ -3 23) (/ (/ 5 -3) 2.0))))
(assert= [0.3333333333333333 -3.5 3.333333333333333E-25] [(double 1/3) (double -7/2) (double 1/3000000000000000000000000)])
;; (str/replace s "" r): the empty string matches before every char and at the end
(assert= ["42842142142442" "x" "-h-é-"] [(clojure.string/replace "8114" "" "42") (clojure.string/replace "" "" "x") (clojure.string/replace "hé" "" "-")])
;; long of an out-of-range double/bigint throws (the C cast was undefined behavior)
(assert= "Value out of range for long: 1.0E19" (try (long 1e19) (catch IllegalArgumentException e (ex-message e))))
(assert= :iae (try (long 100000000000000000000N) (catch IllegalArgumentException e :iae)))
(assert= [0 9223372036854775807 -2 9200000000000000000] [(long ##NaN) (long 9.223372036854775807E18) (long -2.7) (long 9.2e18)])
;; Integer/parseInt is 32-bit; the radix arity takes a sign
(assert= :nfe (try (Integer/parseInt "3000000000") (catch NumberFormatException e :nfe)))
(assert= :nfe (try (Integer/parseInt nil) (catch NumberFormatException e :nfe)))
(assert= [255 -255 12 9223372036854775807] [(Integer/parseInt "ff" 16) (Long/parseLong "-ff" 16) (Long/parseLong "+12" 10) (Long/parseLong "9223372036854775807")])
;; pop: empty is IllegalStateException (it was untyped, so the first catch took it); (pop nil) is nil
(assert= "Can't pop empty vector" (try (pop []) (catch IndexOutOfBoundsException e :wrong) (catch IllegalStateException e (ex-message e))))
(assert= [:ise nil [1] '(2)] [(try (pop (list)) (catch IllegalStateException e :ise)) (pop nil) (pop [1 2]) (pop (list 1 2))])
;; nil / non-number where a number goes: NullPointerException / ClassCastException
(assert= :npe (try (+ 1 nil) (catch ArithmeticException e :wrong) (catch NullPointerException e :npe)))
(assert= :cce (try (+ 1 "a") (catch NullPointerException e :wrong) (catch ClassCastException e :cce)))
(assert= :npe (try (quot nil 2) (catch ArithmeticException e :wrong) (catch NullPointerException e :npe)))

;; claude.clj (`? question` at the REPL): request shape + the clove_eval tool, no network
(require '[claude])
(let [m (claude/first-message "why?" "clove[1]> (+ 1 2)\n[1] 3\n")
      body (claude/request [m])]
  (assert= "user" (get m "role"))
  (assert= true (str/ends-with? (get m "content") "</repl-transcript>\n\nwhy?"))
  (assert= "why?" (get (claude/first-message "why?" "") "content"))
  (assert= ["claude-opus-5-5" "adaptive" true ["clove_lookup" "propose_form"]]
           [(get body "model") (get-in body ["thinking" "type"]) (get body "stream") (mapv #(get % "name") (get body "tools"))])
  (assert= true (map? (json/parse (json/write body)))))
(assert= ":x\n=> 3" (#'claude/eval-code "(println :x) (+ 1 2)"))
(assert= "!! Divide by zero" (#'claude/eval-code "(/ 1 0)"))
(assert= true (str/ends-with? (#'claude/eval-code "(range)") " 49 ...)"))   ; infinite results print capped
(assert= true (str/includes? (claude/lookup "doc" "juxt") "(juxt f g)"))
(assert= "nope-zz does not resolve" (claude/lookup "value" "nope-zz"))
;; SSE: text deltas reach on-text; a tool_use's streamed JSON input reassembles
(let [said (atom "")
      st (reduce #(claude/sse-step %1 %2 (fn [t] (swap! said str t))) {:blocks (sorted-map)}
                 ["event: content_block_start"
                  "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}"
                  "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}"
                  "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"propose_form\",\"input\":{}}}"
                  "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"code\\\": \\\"(inc\"}}"
                  "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\" 1)\\\"}\"}}"
                  "data: {\"type\":\"content_block_stop\",\"index\":1}"
                  "" "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"}}"])]
  (assert= "hi" @said)
  (assert= "tool_use" (:stop st))
  (assert= [{"type" "text" "text" "hi"} {"type" "tool_use" "id" "t" "name" "propose_form" "input" {"code" "(inc 1)"}}]
           (vec (vals (:blocks st)))))
;; clove/sh-lines*: one call per output line, exit status back; a throw closes the pipe
(when clove-test-unix?   ; POSIX sh syntax; Windows popen runs cmd.exe
  (let [ls (atom [])]
    (assert= 3 (clove/sh-lines* "printf 'a\\nb\\n'; exit 3" #(swap! ls conj %)))
    (assert= ["a" "b"] @ls)))
(assert= "stop" (try (clove/sh-lines* "yes" (fn [_] (throw (ex-info "stop" {})))) (catch Exception e (ex-message e))))

;; fixed C buffers used to cut long names/messages/output (the article-inspired
;; audit, 2026-10-21): every one of these was truncated at 63/255/511 chars
(let [L (apply str (repeat 300 "a"))]
  (assert= true (> (count (try (eval (symbol L)) (catch Exception e (ex-message e)))) 300))   ; error message
  (assert= 306 (count (str (read-string (str "::" L)))))                                   ; ::kw → :user/…
  (assert= (str L "/a") (subs (str (first (keys (read-string (str "#:" L "{:a 1}"))))) 1)) ; #:ns{} prefix
  (assert= 601 (count (str (symbol L L))))
  (assert= true (> (count (str (gensym L))) 300))
  (assert= 600 (count (format "%5s" (apply str (repeat 600 "x")))))
  (assert= true (str/includes? (try (long (bigint (apply str (repeat 120 "9")))) (catch Exception e (ex-message e)))
                               (apply str (repeat 120 "9"))))
  (eval (read-string (str "(do (ns longns.x) (def " L " 41) (in-ns 'user))")))
  (assert= 41 (eval (read-string (str "longns.x/" L)))))                                 ; qualified def + lookup
(assert= 1.1111111111111112 (read-string (str "1." (apply str (repeat 70 "1")))))         ; was "number too long"
;; %f of a double is Java's: shortest decimal form, rounded HALF_UP; NaN/Infinity spelled out
(assert= "0.3|0.10000000000000000000|3|-0.01|-0003.14|+1.1| 2.000|1.3     |NaN|Infinity|100000000000000000000000.00|-0.00"
         (format "%.1f|%.20f|%.0f|%.2f|%08.2f|%+.1f|% .3f|%-8.1f|%.3f|%5.1f|%.2f|%.2f" 0.25 0.1 2.5 -0.005 -3.14159 1.05 2.0 1.25 ##NaN ##Inf 1e23 -0.0))

;; ── tasks.clj: clove run <task> / clove tasks / clove new ──────────────────
(require '[tasks])
(let [cfg (tasks/parse-config
            '{:paths [src test]
              :tasks {build "make all"
                      hello (println "hi")
                      test {:doc "run the tests" :task "clove test"}
                      ci {:doc "everything" :depends [build test]}
                      -setup "echo private"}})
      ts (:tasks cfg)]
  (assert= ["src" "test"] (:paths cfg))
  (assert= {:task "make all" :depends []} (get ts "build"))
  (assert= '(println "hi") (:task (get ts "hello")))
  (assert= ["build" "test"] (:depends (get ts "ci")))
  (assert= ["build" "test" "ci"] (tasks/plan ts "ci"))
  ;; listing: hidden names dropped, doc column aligned past the longest name
  (assert= ["build" "ci     everything" "hello" "test   run the tests"]
           (vec (tasks/listing-lines ts)))
  (assert= "test" (tasks/suggest "tset" (keys ts)))
  (assert= nil (tasks/suggest "deploy" (keys ts)))
  (assert= true (str/includes? (try (tasks/plan ts "tst") (catch Exception e (ex-message e)))
                               "Did you mean `test`?")))
;; plan: deps first, each once (diamond), cycles and unknown deps named
(let [ts {"a" {:task "x" :depends ["b" "c"]} "b" {:task "x" :depends ["d"]}
          "c" {:task "x" :depends ["d"]} "d" {:task "x" :depends []}}]
  (assert= ["d" "b" "c" "a"] (tasks/plan ts "a")))
(assert= "dependency cycle: b -> c -> b"
         (try (tasks/plan {"a" {:depends ["b"]} "b" {:depends ["c"]} "c" {:depends ["b"]}} "a")
              (catch Exception e (ex-message e))))
(assert= "task `a` depends on unknown task `zz`"
         (try (tasks/plan {"a" {:task "x" :depends ["zz"]}} "a") (catch Exception e (ex-message e))))
(assert= true (str/includes? (try (tasks/parse-config '{:tasks {x 42}}) (catch Exception e (ex-message e)))
                             "task x"))
(assert= [0 3 1 2] (map #(apply tasks/levenshtein %) [["" ""] ["abc" ""] ["kitten" "sitten"] ["ab" "ba"]]))
;; shell commands: cd to the root, :paths exported, args quoted
(assert= "cd '..' || exit 1; CLOVE_PATH=\"$PWD/src${CLOVE_PATH:+:$CLOVE_PATH}\"; export CLOVE_PATH; echo 'a b' 'it'\\''s'"
         (tasks/shell-command "echo" ["a b" "it's"] ".." ["src"] false))
(assert= "cd /d \"..\\..\" && echo \"x\"" (tasks/shell-command "echo" ["x"] "../.." [] true))
;; clove new: name check + munging (my-app -> ns my-app.core in my_app/core.clj)
(assert= [true true false false] (map tasks/valid-project-name? ["my-app" "acme.tool" "9x" "a/b"]))
(assert= "my_app/core.clj" (tasks/ns->path "my-app.core"))
(let [fs (tasks/scaffold-files "my-app")]
  (assert= #{"clove.edn" "src/my_app/core.clj" "test/my_app/core_test.clj" "README.md" ".gitignore"}
           (set (keys fs)))
  (assert= '(ns my-app.core) (read-string (get fs "src/my_app/core.clj")))
  (assert= ["repl" "run" "test"] (keys (:tasks (tasks/parse-config (read-string (get fs "clove.edn")))))))
;; running: a failing dependency stops the run and its exit status comes back
(when clove-test-unix?
  (let [out (binding [*err* (StringWriter.)] (with-out-str
              (assert= 3 (tasks/run-task (tasks/parse-config '{:tasks {ok "echo ran-ok"
                                                                        bad {:depends [ok] :task "exit 3"}
                                                                        top {:depends [bad] :task "echo NEVER"}}})
                                         "." "top" []))))]
    (assert= true (str/includes? out "ran-ok"))
    (assert= false (str/includes? out "NEVER"))))
(assert= [:x ["a"]] (binding [*out* (StringWriter.)]
                      (tasks/run-task (tasks/parse-config '{:tasks {t (def tasks-test-seen [:x (vec *command-line-args*)])}})
                                      "." "t" ["a"])
                      tasks-test-seen))

;; ── test.clj failure diffs + inspect.clj (pure parts; no tty needed) ────────
(load-file "test.clj")
(assert= [] (clove/diff-paths {:a [1 2] :b #{1}} {:a [1 2] :b #{1}}))       ; equal → empty
(assert= [{:path [:b :c] :expected 2 :actual 3} {:path [:d] :only-in-actual 4}]
         (clove/diff-paths {:a 1 :b {:c 2}} {:a 1 :b {:c 3} :d 4}))
(assert= [{:path [:x 2] :only-in-expected 3}] (clove/diff-paths {:x [1 2 3]} {:x [1 2]}))
(assert= [{:path [1] :expected 2 :actual 9} {:path [2] :only-in-actual 3}]
         (clove/diff-paths '(1 2) [1 9 3]))                                  ; seq vs vector: by index
(assert= [{:path [] :only-in-expected 1} {:path [] :only-in-actual 3}] (clove/diff-paths #{1 2} #{2 3}))
(assert= [{:path [:k] :expected [1] :actual {:a 1}}] (clove/diff-paths {:k [1]} {:k {:a 1}})) ; type mismatch = leaf
(let [d (clove/diff-paths (range 3) (range) 20)]                             ; infinite side: capped walk
  (assert= 20 (count d))
  (assert= true (:truncated (meta d))))
(let [ls (clove/format-diff (clove/diff-paths (vec (range 30)) (vec (range 1 31))) 10)]
  (assert= 11 (count ls))
  (assert= "[0]  expected 0, got 1" (first ls))
  (assert= "… and 20 more" (last ls)))
(assert= ["[:b :c]  expected 2, got 3" "[:d]     only in actual: 4"]
         (clove/format-diff (clove/diff-paths {:b {:c 2}} {:b {:c 3} :d 4})))
;; is: = arguments evaluated once; a failure prints values + diff and the test name
(let [n (atom 0) p @clove/test-pass f @clove/test-fail]
  (is (= 1 (do (swap! n inc) 1)))
  (assert= 1 @n)
  (let [out (with-out-str
              (reset! clove/test-name 'demo-test)
              (testing "ctx" (is (= {:a 1 :b 2} {:a 1 :b 3}) "msg"))
              (is (not= 1 1))
              (reset! clove/test-name nil))]
    (assert= true (str/includes? out "FAIL in (demo-test) ctx  msg\n"))
    (assert= true (str/includes? out "\n    actual: {"))
    (assert= true (str/includes? out "      diff: [:b]  expected 2, got 3\n"))
    (assert= true (str/includes? out "    actual: (not (not= 1 1))")))
  (assert= "" (with-out-str (is (thrown? Exception (throw (ex-info "x" {}))))))
  (reset! clove/test-pass p) (reset! clove/test-fail f))

(require '[inspect])
(defn clove-ti-plain [s] (str/replace s (re-pattern "\u001b\\[[0-9]*m") ""))   ; drop SGR codes
(def clove-ti-data (sorted-map :a [1 2 {:b (range)}] :name "hello world"))   ; sorted: stable row order
(let [s0 (inspect/init clove-ti-data 6 40)
      ls (str/split-lines (inspect/render s0 6 40))]
  (assert= 6 (count ls))
  (assert= "root  sorted-map, 2 entries" (first ls))
  (assert= true (str/starts-with? (second ls) "\u001b[7m> :a  "))           ; selected row
  (assert= true (str/ends-with? (second ls) "…\u001b[0m"))                  ; preview truncated
  (assert= true (every? #(<= (count %) 40) (map clove-ti-plain ls)))
  (assert= "  :name  \"hello world\"" (nth ls 2)))
(let [s (reduce inspect/step (inspect/init clove-ti-data 6 40) ["l" "j" "j" "j" "j"])] ; clamp at last
  (assert= [1 2 {:b :x}] (update (inspect/current s) 2 (constantly {:b :x})))
  (assert= 2 (:sel (peek (:stack s))))
  (let [s (reduce inspect/step s ["\r" "\r"])                              ; into {:b ..}, then (range)
        ls (str/split-lines (inspect/render s 6 40))]
    (assert= "root > :a > 2 > :b  lazy-seq, 4+ items…" (first ls))       ; never counted
    (assert= 4 (count (:stack s)))
    (let [back (reduce inspect/step s ["h" "h"])]
      (assert= 2 (:sel (peek (:stack back))))                              ; selection restored
      (assert= "root > :a" (str/join " > " (map :crumb (:stack back))))))
  (let [s (reduce inspect/step s ["\r" "\r" "\u001b[6~" "\u001b[6~"])]   ; page down the infinite seq
    (assert= 8 (:sel (peek (:stack s))))
    (assert= 5 (:scroll (peek (:stack s))))
    (assert= 0 (:sel (peek (:stack (inspect/step s "g")))))))
(assert= 0 (:sel (peek (:stack (inspect/step (inspect/init [1 2]) "k")))))   ; clamp at top
(assert= 1 (count (:stack (inspect/step (inspect/init [1]) "h"))))           ; can't go above root
(assert= true (:done (inspect/step (inspect/init 1) "q")))
(assert= true (:done (inspect/step (inspect/init 1) nil)))                   ; EOF quits
(assert= 41 (inspect/current (inspect/step (inspect/init 41) "\r")))          ; scalar: no children
(assert= 999 (:sel (peek (:stack (inspect/step (inspect/init (vec (range 1000)) 10 40) "G")))))
(assert= true (string? (inspect/render (inspect/init (range)) 10 40)))        ; infinite root terminates
(assert= "root  atom, 1 item" (first (str/split-lines (inspect/render (inspect/init (atom {:x 1})) 5 40))))
(assert= ["root  string, 3 lines" (str "> " (apply str (repeat 28 "a")))]  ; long strings wrap
         (map clove-ti-plain
              (take 2 (str/split-lines (inspect/render (inspect/init (apply str (repeat 60 "a"))) 6 30)))))
(when-not (clove/isatty*)              ; under a terminal this would open the TUI
  (let [r (atom nil)
        out (with-out-str (reset! r (inspect/inspect {:a 1})))]
    (assert= ["{:a 1}\n" {:a 1}] [out @r])))                                ; pprint + return

;; = between a finite and an infinite seq walks lazily and stops (was a hang)
(assert= [false false false true] [(= [0 1 2] (range)) (= (range 3) (range)) (= (range) '(0 1)) (= (range 3) [0 1 2])])

;; (long ratio) out of range is IllegalArgumentException with the quotient, as RT.longCast
(assert= "Value out of range for long: 32281802128991715324"
         (try (long (* -7/2 -9223372036854775807)) (catch ArithmeticException e :ae) (catch IllegalArgumentException e (ex-message e))))

;; ── everyday sweep (2026-11-01): silent-wrong results and missing core fns ──
;; maps keep insertion order at every size (small maps: array form, like the JVM)
(assert= "{:a 1, :b 2, :c 3}" (pr-str {:a 1 :b 2 :c 3}))
(assert= [:z :y :x :w :v :u :t :s :r :q] (keys (reduce (fn [m k] (assoc m k 1)) {} [:z :y :x :w :v :u :t :s :r :q])))
(assert= "{:a 1, :c 3}" (pr-str (dissoc {:a 1 :b 2 :c 3} :b)))
(assert= "{:a 9, :b 2}" (pr-str (assoc {:a 1 :b 2} :a 9)))                  ; replacing keeps the slot
(assert= [0 1 2 18 19] (keys (reduce dissoc (into {} (map vector (range 20) (range 20))) (range 3 18))))
(assert= [3 4 0] (keys (-> (into {} (map vector (range 12) (range 12))) (#(apply dissoc % (range 12))) (assoc 3 3 4 4 0 0))))
(let [big (into {} (map vector (range 100) (range 100)))
      churned (reduce (fn [m i] (assoc (dissoc m i) i i)) big (range 0 100 2))]   ; tombstones + compaction
  (assert= (concat (range 1 100 2) (range 0 100 2)) (keys churned))
  (assert= 100 (count churned))
  (assert= true (= big churned))
  (assert= (hash big) (hash churned)))
(assert= {\h 1 \e 1 \l 2 \o 1} (frequencies "hello"))
(assert= "{\\h 1, \\e 1, \\l 2, \\o 1}" (pr-str (frequencies "hello")))
;; spit :append appends (it overwrote)
(let [f (str (System/getProperty "java.io.tmpdir") "/clove-spit-" (rand-int 1000000) ".txt")]
  (spit f "a") (spit f "b" :append true) (spit f "c" :append true)
  (assert= "abc" (slurp f))
  (spit f "x" :append false)
  (assert= "x" (slurp f))
  (assert= true (.delete (java.io.File. f))))
;; atom :validator / :meta and set-validator! (were ignored / missing)
(let [a (atom 1 :validator pos? :meta {:k 1})]
  (assert= {:k 1} (meta a))
  (assert= [:ise "Invalid reference state" 1] (try (reset! a -1) (catch IllegalStateException e [:ise (ex-message e) @a])))
  (assert= 1 (try (swap! a - 5) (catch IllegalStateException e @a)))
  (assert= 2 (swap! a inc)))
(let [a (atom 2)]
  (set-validator! a even?)
  (assert= even? (get-validator a))
  (assert= 2 (try (reset! a 3) (catch IllegalStateException e @a)))
  (assert= :ise (try (set-validator! (atom 1) even?) (catch IllegalStateException e :ise))))
;; clojure.java.shell/sh: an argv, :in :env :dir, and separate :err
(when clove-test-unix?
  (require '[clojure.java.shell :as shell])
  (assert= "hi there\n" (:out (shell/sh "echo" "hi" "there")))
  (assert= "hi there\n" (:out (sh "echo" "hi" "there")))                  ; multi-arg core sh too
  (assert= "piped" (:out (shell/sh "cat" :in "piped")))
  (assert= "/\n" (:out (shell/sh "pwd" :dir "/")))
  (assert= "v\n" (:out (shell/sh "sh" "-c" "echo $X" :env {"X" "v" "PATH" (System/getenv "PATH")})))
  (assert= ["" "e\n" 3] ((juxt :out :err :exit) (shell/sh "sh" "-c" "echo e >&2; exit 3")))
  (assert= "/\n" (shell/with-sh-dir "/" (:out (shell/sh "pwd"))))
  (assert= :ioe (try (shell/sh "no-such-program-xyz") (catch java.io.IOException e :ioe)))
  (assert= "ok\n" (:out (sh "echo ok"))))                                 ; one string: still a shell line
;; with-in-str feeds read-line / read
(assert= ["a" "b" nil] (with-in-str "a\nb\n" [(read-line) (read-line) (read-line)]))
(assert= ['(+ 1 2) :k] (with-in-str "(+ 1 2) :k" [(read) (read)]))
(assert= [1 :eof] (let [r (java.io.PushbackReader. (java.io.StringReader. "1"))] [(read r false :eof) (read r false :eof)]))
(assert= [[1 2] "[1 2]"] (with-in-str "[1 2] 3" (read+string)))
;; java.io.File is a value: name/parent/exists/mkdirs/listFiles, io/file, file-seq
(assert= ["b.txt" "/a" "/a/b.txt"] (let [f (java.io.File. "/a/b.txt")] [(.getName f) (.getParent f) (str f)]))
(assert= "a/b/c.txt" (str (clojure.java.io/file "a" "b" "c.txt")))
(assert= "y.clj" (.getName (clojure.java.io/file "x/y.clj")))
(assert= false (.exists (java.io.File. "/nonexistent-clove-xyz")))
(let [root (str (System/getProperty "java.io.tmpdir") "/clove-ft-" (rand-int 1000000))
      f (clojure.java.io/file root "mp" "a" "b.txt")]
  (clojure.java.io/make-parents f)
  (spit f "hello")
  (assert= [true 5 "hello"] [(.isFile f) (.length f) (slurp f)])
  (assert= ["a"] (map #(.getName %) (.listFiles (java.io.File. root "mp"))))
  (assert= 1 (count (filter #(.isFile %) (file-seq (clojure.java.io/file root)))))
  (assert= :ioe (try (clojure.java.io/delete-file (str root "/nope")) (catch java.io.IOException e :ioe)))
  (assert= true (clojure.java.io/delete-file (str root "/nope") true))
  (assert= [true true true true] (mapv #(.delete (clojure.java.io/file %)) [f (str root "/mp/a") (str root "/mp") root])))
(let [t (java.io.File/createTempFile "abc" ".txt")]
  (assert= [true true] [(.exists t) (str/ends-with? (str t) ".txt")])
  (.delete t))
(assert= "#object[java.io.File" (subs (pr-str (java.io.File. "x")) 0 20))
;; .getBytes is a byte array of UTF-8; String. decodes it
(assert= [104 -61 -87] (vec (.getBytes "hé")))
(assert= [true "hé"] [(bytes? (.getBytes "a")) (String. (.getBytes "hé"))])
(assert= "5d41402abc4b2a76b9719d911017c592"                                ; the md5 idiom still works
         (format "%032x" (BigInteger. 1 (.digest (MessageDigest/getInstance "MD5") (.getBytes "hello")))))
;; primitive arrays fill with their zero value
(assert= [[0 0 0] [0.0 0.0] [nil nil]] [(vec (make-array Long/TYPE 3)) (vec (make-array Double/TYPE 2)) (vec (make-array Object 2))])
(assert= [[0 0 0] [0 0 0]] (mapv vec (make-array Long/TYPE 2 3)))
(assert= [[\a \b] ["a" "b"] [:a "b"]] [(vec (char-array "ab")) (vec (into-array String ["a" "b"])) (vec (to-array [:a "b"]))])
;; str of a regex is its source; exceptions print like the JVM
(assert= ["a+b" "x.y"] [(str #"a+b") (str (re-pattern "x.y"))])
(assert= "clojure.lang.ExceptionInfo: m {:a 1}" (str (ex-info "m" {:a 1})))
(assert= ["java.lang.Exception: x" "java.lang.RuntimeException"] [(str (Exception. "x")) (str (RuntimeException.))])
(assert= "java.lang.ArithmeticException: Divide by zero" (try (/ 1 0) (catch Exception e (str e))))
(assert= "Divide by zero" (try (/ 1 0) (catch Exception e (ex-message e))))
(assert= true (str/starts-with? (pr-str (ex-info "m" {:a 1})) "#error {\n :cause \"m\"\n :data {:a 1}"))
(assert= nil (ex-message (Exception.)))
(assert= "java.lang.Exception: boom" (first (str/split-lines (with-out-str (binding [*err* *out*] (.printStackTrace (Exception. "boom")))))))
(assert= {:cause "inner" :data {:d 1} :n 2}
         (let [m (Throwable->map (ex-info "outer" {} (ex-info "inner" {:d 1})))] {:cause (:cause m) :data (:data m) :n (count (:via m))}))
;; macroexpand-1 shows the JVM expansion of the forms clove implements natively
(assert= '(if a (do b c)) (macroexpand-1 '(when a b c)))
(assert= '(if a b (clojure.core/cond c d)) (macroexpand-1 '(cond a b c d)))
(assert= '(if a nil (do b)) (macroexpand '(when-not a b)))
(assert= [3 3] [(eval (macroexpand-1 '(and 1 2 3))) (eval (macroexpand-1 '(or nil false 3)))])
;; read / read-line on a real stdin pipe share a pushback buffer (read used to drop the rest of the line)
(when clove-test-unix?
  (assert= "[(+ 1 2) \" :k\" \"next\" :eof]\n"
           (:out (sh (str (clove/exe-dir*) "/clove") "-e" "(prn [(read) (read-line) (read-line) (read *in* false :eof)])" :in "(+ 1 2) :k\nnext\n")))
  (assert= "(+ 1 2) :k [3] :eof\n"
           (:out (sh (str (clove/exe-dir*) "/clove") "-e" "(prn (read) (read) (read) (read *in* false :eof))" :in "(+ 1\n 2) :k [3]")))
  ;; *in* is stdin: (slurp *in*) and line-seq over a reader of it (slurp *in* used to open "")
  (assert= "[\"abc\" \"(1 2)\\nlast\"]\n"
           (:out (sh (str (clove/exe-dir*) "/clove") "-e" "(prn [(read-line) (slurp *in*)])" :in "abc\n(1 2)\nlast")))
  (assert= "[\"x\" \"y\"] 0\n"                                         ; the first line-seq drains stdin
           (:out (sh (str (clove/exe-dir*) "/clove") "-e"
                     "(prn (vec (line-seq (java.io.BufferedReader. *in*))) (count (line-seq (java.io.BufferedReader. (java.io.InputStreamReader. System/in)))))"
                     :in "x\ny\n"))))
;; *command-line-args*: the script args (a seq), nil when none
(when clove-test-unix?
  (let [exe (str (clove/exe-dir*) "/clove")
        f (str (System/getProperty "java.io.tmpdir") "/clove-cla-" (rand-int 1000000) ".clj")]
    (spit f "(prn *command-line-args*)")
    (assert= "(\"a\" \"b\")\nnil\n" (str (:out (sh exe f "a" "b")) (:out (sh exe f))))
    (.delete (java.io.File. f))))
;; missing clojure.core fns
(assert= "a-5" (with-out-str (printf "%s-%d" "a" 5)))
(assert= "1\n2" (with-out-str (print 1) (newline) (print 2)))
(assert= [true false nil] [(parse-boolean "true") (parse-boolean "false") (parse-boolean "yes")])
(assert= [true true false true false] [(infinite? ##Inf) (infinite? ##-Inf) (infinite? 1.0) (NaN? ##NaN) (NaN? 1.0)])
(assert= 42 (load-string "(def ls-x 40) (+ ls-x 2)"))
(assert= true (bound? #'inc))
(assert= 12 (with-local-vars [x 1 y 2] (var-set x 10) (+ (var-get x) (var-get y))))
(assert= ["A" "B"] (map (memfn toUpperCase) ["a" "b"]))
(assert= "el" ((memfn substring start end) "hello" 1 3))
(let [seen (atom []) f #(swap! seen conj %)]
  (add-tap f) (tap> 1) (tap> 2) (remove-tap f) (tap> 3)
  (assert= [1 2] @seen))
(assert= ['([0 1 2] [3 4 5]) '([0 1 2] [3 4 5] [6 7]) [[0 1] '(2 3 4)]] [(partitionv 3 (range 8)) (partitionv-all 3 (range 8)) (splitv-at 2 (range 5))])
(assert= true (vector? (first (partitionv 2 [1 2 3 4]))))
(assert= [0 1 4 9 16] (vec (iteration (fn [k] (when (< k 5) {:v (* k k) :k (inc k)})) :initk 0 :vf :v :kf :k)))
(assert= [[1] [2] [3]] (vec (iteration (fn [p] {:items [p] :next (when (< p 3) (inc p))}) :initk 1 :vf :items :kf :next)))
(let [a (long-array [1 2 3])]
  (assert= [10 20 30] (vec (amap a i r (* 10 (aget a i)))))
  (assert= 6 (areduce a i s 0 (+ s (aget a i)))))
(assert= ["3.1429M" "3.6M" "0.3333333333M" "0.667M" "0.25M"]
         (map pr-str [(with-precision 5 (/ 22M 7)) (with-precision 2 (+ 1.234M 2.345M)) (with-precision 10 (/ 1M 3))
                      (with-precision 3 :rounding HALF_UP (/ 2M 3)) (with-precision 3 (/ 1M 4))]))
(assert= :ae (try (/ 1M 3) (catch ArithmeticException e :ae)))            ; no precision: still exact
(assert= [-4 3 1 -1] [(Math/floorDiv -7 2) (Math/floorDiv 7 2) (Math/floorMod -7 2) (Math/floorMod 7 -2)])
(defn clove-test-pi2 [] (* 2 (Math/PI)))                                  ; compiled body too
(assert= [3.141592653589793 9223372036854775807 6.283185307179586] [(Math/PI) (Long/MAX_VALUE) (clove-test-pi2)])
;; regex (?i) and (?m) flags (were "unsupported flag")
(assert= ["HELLO" ["A" "b" "C"] "ABC" ["a1" "2c"]]
         [(re-find #"(?i)hello" "Say HELLO") (re-seq #"(?i)[a-c]" "xAbCd") (re-matches #"(?i)abc" "ABC") (str/split "a1B2c" #"(?i)b")])
(assert= [["one" "three"] "two" nil "b"] [(re-seq #"(?m)^\w+" "one two\nthree four") (re-find #"(?m)two$" "one two\nthree")
                                         (re-matches #"(?m)a$" "a\n") (re-find #"(?i)[^a]" "Ab")])
(assert= "Jello" (str/replace "Hello" #"(?i)h" "J"))
;; re-matcher: a stateful matcher for re-find / re-groups
(let [m (re-matcher #"(\d+)" "a12b345")]
  (assert= [["12" "12"] ["12" "12"] ["345" "345"] nil] [(re-find m) (re-groups m) (re-find m) (re-find m)]))
(assert= ["1" "2"] (let [m (re-matcher #"\d" "x1y2")] (loop [acc []] (if-let [x (re-find m)] (recur (conj acc x)) acc))))
;; format: %,d %,f %b %c %n %S and %2$s argument indexes
(assert= ["1,234,567" "-1,234" "9,876,543.22" "false" "true" "z" "b a" "\n" "ABC" "true  |" "    -1,234|"]
         [(format "%,d" 1234567) (format "%,d" -1234) (format "%,.2f" 9876543.219) (format "%b" nil) (format "%b" 0)
          (format "%c" \z) (format "%2$s %1$s" "a" "b") (format "%n") (format "%S" "abc") (format "%-6b|" true) (format "%,10d|" -1234)])
;; String / Character interop
(assert= [["a" "b" "" "c"] ["a" "b" "c"] ["a" "b,c"] [""]]
         [(vec (.split "a,b,,c,," ",")) (vec (.split "a1b2c3" "\\d")) (vec (.split "a,b,c" "," 2)) (vec (.split "" ","))])
(assert= [true false true "ababab" "a-b-c" 3 -1] [(.isEmpty "") (.isEmpty "a") (.equalsIgnoreCase "AbC" "aBc") (.repeat "ab" 3)
                                                 (String/join "-" ["a" "b" "c"]) (.lastIndexOf "hello" "l") (.indexOf "hello" "z")])
(assert= [true false true false true \A \q 7 10]
         [(Character/isLetter \a) (Character/isLetter \1) (Character/isUpperCase \A) (Character/isUpperCase \a) (Character/isLowerCase \a)
          (Character/toUpperCase \a) (Character/toLowerCase \Q) (Character/getNumericValue \7) (Character/getNumericValue \a)])
(require (quote clojure.java.io))
(assert= ["abc" "x\ny"] [(slurp (java.io.StringReader. "abc")) (slurp (clojure.java.io/reader (java.io.StringReader. "x\ny")))])
;; java.util collections seq, count, compare and print by their contents
(let [l (java.util.ArrayList.)]
  (.add l 1) (.add l 2)
  (assert= ['(1 2) [1 2] 2 2 2 "[1 2]"] [(seq l) (into [] l) (count l) (.size l) (.get l 1) (pr-str l)]))
(assert= ['(1 2 3) 3 6] (let [l (java.util.ArrayList. [3 1 2])] [(sort l) (first l) (reduce + l)]))
(assert= true (= (java.util.ArrayList. [1 2]) [1 2]))
(let [m (java.util.HashMap.)]
  (assert= nil (.put m :a 1))
  (assert= 1 (.put m :a 5))                                                ; returns the old value
  (.put m :b 2)
  (assert= [5 2 2 true {:a 5 :b 2} 9] [(get m :a) (.get m :b) (count m) (.containsKey m :a) (into {} m) (.getOrDefault m :z 9)]))
(assert= [2 true #{1 2}] (let [s (java.util.HashSet. [1 2 2])] [(count s) (.contains s 2) (into #{} s)]))
(assert= [2 2 1 3 0] (let [d (java.util.ArrayDeque.)] (.push d 1) (.push d 2) (.offer d 3) [(.peek d) (.pop d) (.poll d) (.pollLast d) (.size d)]))
(assert= [3 [1 2]] [(.peek [1 2 3]) (.pop [1 2 3])])                       ; persistent stacks keep .peek/.pop
;; java.time zones and formatters (DST and pattern cases vs the JVM: conformance.txt)
(assert= ["1970-01-01T05:30+05:30" "Z" "14:07" "2024-03-05 2:07 PM Tue Mar"]
         (let [t (java.time.LocalDateTime/of 2024 3 5 14 7)]
           [(str (java.time.ZonedDateTime/ofInstant (java.time.Instant/ofEpochSecond 0) (java.time.ZoneId/of "+5:30")))
            (str java.time.ZoneOffset/UTC)
            (.format t (java.time.format.DateTimeFormatter/ofPattern "HH:mm"))
            (.format (java.time.format.DateTimeFormatter/ofPattern "yyyy-MM-dd h:mm a EEE MMM") t)]))
(assert= "05/03/24" (.format (java.time.LocalDate/of 2024 3 5) (java.time.format.DateTimeFormatter/ofPattern "dd/MM/yy")))
(assert= [12 "DECEMBER" 2] [(.getValue (.getMonth (java.time.LocalDate/of 2024 12 1))) (str (.getMonth (java.time.LocalDate/of 2024 12 1))) (.getValue (first {:a 2}))])
(assert= "Unknown time-zone ID: Bad/Zone" (try (java.time.ZoneId/of "Bad/Zone") (catch Exception e (ex-message e))))
(assert= :threw (try (java.time.LocalDate/parse "01/02/2024" (java.time.format.DateTimeFormatter/ofPattern "dd/MM/yyyy")) (catch Exception e :threw)))
(when (clove/tz-offset-ms* 0 "America/New_York")   ; needs a zone database
  (assert= "2024-12-31T23:59-05:00[America/New_York]"   ; offset across New Year of a leap year
           (str (java.time.ZonedDateTime/of 2024 12 31 23 59 0 0 (java.time.ZoneId/of "America/New_York"))))
  (let [local (clove/tz-offset-ms* 0)]                  ; a zone lookup leaves TZ alone
    (java.time.ZoneId/of "Asia/Tokyo")
    (assert= local (clove/tz-offset-ms* 0))))
(let [f (java.io.File/createTempFile "clove" "copy")]
  (clojure.java.io/copy (byte-array [65 -1 0 66]) f)
  (assert= [65 -1 0 66] (vec (.getBytes (slurp f))))
  (.delete f))
(require '[babashka.fs :as bfs])
(assert= ["2026/input/01.txt" "/a/b" "a" "/"] [(bfs/path "2026" "input" "01.txt") (bfs/path "/a/" "/b") (bfs/path "a" "") (bfs/path "/")])
;; babashka.curl: the cookie stays out of argv, the last response head counts, 404 throws
(when-not (= :windows (clove/os*))
  (let [T (str (java.io.File/createTempFile "clove" "curl") ".d")
        run (fn [code]
              (sh "mkdir" "-p" T)
              (spit (str T "/curl") (str "#!/bin/sh\necho \"$@\" > " T "/argv\ncat > " T "/cfg\n"
                                         "h=$(sed -n 's/^dump-header = \"\\(.*\\)\"/\\1/p' " T "/cfg)\n"
                                         "printf 'HTTP/1.1 302 Found\\r\\nA: b\\r\\n\\r\\nHTTP/2 " code "\\r\\nSet-Cookie: x=1\\r\\nset-cookie: y=2\\r\\n\\r\\n' > \"$h\"\n"
                                         "printf 'a\\377b'\n"))
              (sh "chmod" "+x" (str T "/curl"))
              (spit (str T "/t.clj") (str "(require '[babashka.curl :as c]) (let [r (try (c/get \"http://h/\" {:headers {\"Cookie\" \"s=\\\"q\"} :query-params {:a \"b c\"} :as :bytes}) (catch Exception e {:ex (ex-message e)}))] (prn (update r :body vec)))"))
              (read-string (:out (sh (str "PATH=" T ":$PATH ./clove " T "/t.clj")))))]
    (assert= {:status 200 :headers {"set-cookie" ["x=1" "y=2"]} :body [97 -1 98] :err "" :exit 0} (run "200"))
    (assert= "-q -K -\n" (slurp (str T "/argv")))
    (assert= true (str/includes? (slurp (str T "/cfg")) "header = \"Cookie: s=\\\"q\"\n"))
    (assert= true (str/includes? (slurp (str T "/cfg")) "url = \"http://h/?a=b%20c\""))
    (assert= "babashka.curl: status 404" (:ex (run "404")))
    ;; bb.edn tasks: exec with :org.babashka/cli metadata, shell without a shell
    (sh "mkdir" "-p" (str T "/src"))
    (spit (str T "/bb.edn") "{:paths [\"src\"] :tasks {:init (def base 10) go {:doc \"d\" :task (exec 'tk/go)} s (shell \"echo 'a b'  x=\\\"c $d\\\"\" \"e;f\") bad (do (shell {:continue true} \"false\") (shell \"false\"))}}")
    (spit (str T "/src/tk.clj") "(ns tk)\n(defn go \"d\" {:org.babashka/cli {:coerce {:year :int} :alias {:y :year}}} [m] (prn m))\n")
    (let [c (.getAbsolutePath (java.io.File. "./clove"))
          run (fn [a] (sh (str "cd " T " && " c " run " a " 2>&1")))]
      (assert= "{:year 2026}\n" (:out (run "go -y 2026")))
      (assert= "a b x=c $d e;f\n" (:out (run "s")))
      (assert= 1 (:exit (run "bad"))))
    (sh "rm" "-r" T)))

;; java.time.LocalDate
(assert= ["2024-01-15" 2024 3 5 "2024-04-04" "2024-02-29" "2024-02-29" "2025-02-28" "TUESDAY"]
         (let [d (java.time.LocalDate/parse "2024-03-05")]
           [(str (java.time.LocalDate/of 2024 1 15)) (.getYear d) (.getMonthValue d) (.getDayOfMonth d) (str (.plusDays d 30))
            (str (.minusDays (java.time.LocalDate/parse "2024-03-01") 1)) (str (.plusMonths (java.time.LocalDate/parse "2024-01-31") 1))
            (str (.plusYears (java.time.LocalDate/parse "2024-02-29") 1)) (str (.getDayOfWeek d))]))
(assert= [true 28 61 10957 "2022-01-08" true 60]
         [(.isLeapYear (java.time.LocalDate/of 2024 1 1)) (.lengthOfMonth (java.time.LocalDate/of 2023 2 1))
          (.getDayOfYear (java.time.LocalDate/of 2024 3 1)) (.toEpochDay (java.time.LocalDate/of 2000 1 1))
          (str (java.time.LocalDate/ofEpochDay 19000)) (= (java.time.LocalDate/of 2024 1 1) (java.time.LocalDate/parse "2024-01-01"))
          (.between java.time.temporal.ChronoUnit/DAYS (java.time.LocalDate/of 2024 1 1) (java.time.LocalDate/of 2024 3 1))])
(assert= true (boolean (re-matches #"\d{4}-\d{2}-\d{2}" (str (java.time.LocalDate/now)))))
;; clojure.pprint/print-table and cl-format
(assert= "\n| :a | :b |\n|----+----|\n|  1 |  2 |\n| 33 |  4 |\n" (with-out-str (clojure.pprint/print-table [{:a 1 :b 2} {:a 33 :b 4}])))
(assert= ["3 items" "1 item" "5 items" "1, 2, 3" "   42|00007|1,234,567" "\"s\" and s" "yes" "one" "ab        |        cd|" "3.14" "101 10 ff" ":a=1 :b=2 " "Hello\nWorld"]
         [(clojure.pprint/cl-format nil "~a items" 3) (clojure.pprint/cl-format nil "~d item~:p" 1) (clojure.pprint/cl-format nil "~d item~:p" 5)
          (clojure.pprint/cl-format nil "~{~a~^, ~}" [1 2 3]) (clojure.pprint/cl-format nil "~5d|~5,'0d|~:d" 42 7 1234567)
          (clojure.pprint/cl-format nil "~s and ~a" "s" "s") (clojure.pprint/cl-format nil "~:[no~;yes~]" true)
          (clojure.pprint/cl-format nil "~[zero~;one~;two~]" 1) (clojure.pprint/cl-format nil "~10a|~10@a|" "ab" "cd")
          (clojure.pprint/cl-format nil "~,2f" 3.14159) (clojure.pprint/cl-format nil "~b ~o ~x" 5 8 255)
          (clojure.pprint/cl-format nil "~:{~a=~a ~}" [[:a 1] [:b 2]]) (clojure.pprint/cl-format nil "Hello~%World")])
;; cl-format ~r spells numbers (it printed digits), ~e/~f/~$ match the JVM's layout, plus ~( ~) ~t ~* ~:c
(assert= ["one thousand, two hundred thirty-four" "twenty-second" "MCMXCIV" "minus seven" "101"]
         (map #(clojure.pprint/cl-format nil %1 %2) ["~r" "~:r" "~@r" "~r" "~2r"] [1234 22 1994 -7 5]))
(assert= ["1.2345678E+4" "1.000E+1" "-1.234E-3" "1000000000000000000000.0" "0.00001" "-1234.50" "0001.50" "+2.00"]
         (map #(clojure.pprint/cl-format nil %1 %2) ["~e" "~,3e" "~e" "~f" "~f" "~$" "~,4$" "~@$"] [12345.678 9.9996 -0.001234 1e21 1e-5 -1234.5 1.5 2]))
(assert= ["Space" "\\a" "Big-World Foo" "Hello world" "HELLO" "ab   |" "3" "1 2 1"]
         [(clojure.pprint/cl-format nil "~:c" \space) (clojure.pprint/cl-format nil "~@c" \a) (clojure.pprint/cl-format nil "~:(~a~)" "big-world foo")
          (clojure.pprint/cl-format nil "~@(~a~)" "hello WORLD") (clojure.pprint/cl-format nil "~:@(~a~)" "hello") (clojure.pprint/cl-format nil "ab~5,4t|")
          (clojure.pprint/cl-format nil "~2*~a" 1 2 3) (clojure.pprint/cl-format nil "~a ~a ~2:*~a" 1 2)])
(assert= :iae (try (clojure.pprint/cl-format nil "~<~a~>" 1) (catch IllegalArgumentException e :iae)))   ; unsupported: loud
;; map->R gives absent fields nil (they were missing, so = against ->R failed)
(defrecord CloveMR [a b])
(assert= [nil true true 1] (let [r (map->CloveMR {:a 5 :z 1})] [(:b r) (contains? r :b) (= (map->CloveMR {:a 5}) (->CloveMR 5 nil)) (:z r)]))
;; core vars carry :doc; seque is a seq; System/getProperty knows the common keys; time prints with prn
(assert= true (string? (:doc (meta #'map))))
(assert= '(1 2 3) (seque [1 2 3]))
(assert= [true "dflt"] [(string? (System/getProperty "user.dir")) (System/getProperty "nope.prop" "dflt")])
(assert= true (str/starts-with? (with-out-str (time 1)) "\"Elapsed time: "))

;; ── workstream C: host IO, processes, batteries ──
;; tasks.clj: cmd.exe has no escape for " or %, so such args are refused;
;; trailing backslashes are doubled so the child's argv keeps them
(require '[tasks :as clove-wc-t])
(assert= :refused (try (clove-wc-t/shell-quote true "a\" & calc & \"") (catch Exception e :refused)))
(assert= :refused (try (clove-wc-t/shell-quote true "%PATH%") (catch Exception e :refused)))
(assert= "\"a & b\"" (clove-wc-t/shell-quote true "a & b"))
(assert= "\"C:\\dir\\\\\"" (clove-wc-t/shell-quote true "C:\\dir\\"))
;; bencode lengths and network framing count UTF-8 bytes, not codepoints
(require '[nrepl :as clove-wc-n])
(assert= "d5:value4:\"é\"e" (clove-wc-n/bencode {"value" "\"é\""}))
(assert= [{"code" "\"é\""} ""] (clove-wc-n/bdecode "d4:code4:\"é\"e"))
(assert= [{"code" "(str \"日本語 é\")" "x" ["ü" 1]} ""]
         (clove-wc-n/bdecode (clove-wc-n/bencode {"code" "(str \"日本語 é\")" "x" ["ü" 1]})))
(assert= nil (clove-wc-n/bdecode "4:\"é"))                ; 3 of 4 bytes: incomplete
(when clove-test-coro?
  (require '[http :as clove-wc-h] '[csp :as clove-wc-csp])
  (clove-wc-h/serve 8096 (clove-wc-h/router
                          [[:post "/echo" (fn [req] (str (count (:body req)) ":" (clove/str-nbytes* (:body req))))]]))
  (assert= "11:13" (:body (clove-wc-csp/<!! (clove-wc-h/post "http://127.0.0.1:8096/echo" "héllo wörld"))))
  (assert= "40000:60000" (:body (clove-wc-csp/<!! (clove-wc-h/post "http://127.0.0.1:8096/echo"
                                                                  (apply str (repeat 20000 "aé"))))))
  (binding [clove-wc-h/*max-body-bytes* 10]                ; request size is capped
    (assert= 413 (:status (clove-wc-csp/<!! (clove-wc-h/post "http://127.0.0.1:8096/echo" "01234567890"))))))
(when clove-test-unix?
  ;; IO errors throw (spit to a full disk returned nil; slurp of a dir gave "")
  (assert= "/tmp (Is a directory)"
           (try (slurp "/tmp") (catch java.io.FileNotFoundException e (ex-message e))))
  (assert= "/clove-no-such-dir/x (No such file or directory)"
           (try (spit "/clove-no-such-dir/x" "a") (catch java.io.FileNotFoundException e (ex-message e))))
  (when (clove/file-op* :exists "/dev/full")
    (assert= "No space left on device"
             (try (spit "/dev/full" "hello") (catch java.io.IOException e (ex-message e)))))
  ;; a child killed by a signal exits 128+sig, not 0
  (assert= 137 (:exit (sh "kill -9 $$")))
  (assert= 143 (clove/sh-lines* "kill -TERM $$" identity))
  (assert= 137 (:exit (sh "sh" "-c" "kill -9 $$")))
  ;; C nREPL server: a bencode length past 2^64 or 64 MB closes the session
  ;; (it wrapped to malloc(0) and overflowed, or tried to read 4 GB); the
  ;; server keeps serving the next client
  ;; The client runs in its own clove under a perl alarm, so a server that
  ;; never answers fails the test instead of hanging the suite.
  (let [T (str (System/getProperty "java.io.tmpdir") "/clove-nrepl-c1")
        exe (str (clove/exe-dir*) "/clove")
        _ (clove/file-op* :mkdirs T)
        client (str T "/client.clj")
        ;; no `timeout` wrapper: macOS doesn't ship one; the finally kills it
        ;; `exec` so $! is the server itself: with `cd && cmd &` some shells
        ;; (bash on macOS) background a subshell, the kill missed the
        ;; server, and the orphan kept the CI job open for 30 minutes
        pid (str/trim (:out (sh (str "(cd '" T "' && exec env -u CLOVE_GC_STRESS " exe
                                     " nrepl 8095 </dev/null >/dev/null 2>&1) & echo $!"))))]
    (spit client (str "(defn conn [] (loop [i 0] (or (try (tcp/connect \"127.0.0.1\" 8095) (catch Exception e nil))"
                      "  (when (< i 100) (Thread/sleep 50) (recur (inc i))))))\n"
                      "(defn ask [msg] (when-let [fd (conn)] (tcp/send fd msg) (let [r (tcp/recv fd)] (tcp/close fd) r)))\n"
                      ;; UUID-shaped: Conjure parses the first 8 chars as hex
                      "(defn new-session? [r] (boolean (re-find #\"new-session36:[0-9a-f]{8}-\" (str r))))\n"
                      ;; the server must be up first, or the nil answers prove nothing
                      "(prn [(new-session? (ask \"d2:op5:clonee\"))\n"
                      "      (ask \"d18446744073709551615:abcd\") (ask \"d2:op4000000000:xyz\") (ask \"d2:op1x:y\")\n"
                      "      (new-session? (ask \"d2:op5:clonee\"))])\n"))
    (try
      (assert= "[true nil nil nil true]"
               (str/trim (:out (sh "perl" "-e" "alarm 30; exec @ARGV" exe client))))
      (finally
        (sh (str "kill " pid))
        (sh (str "rm -rf '" T "'")))))
  ;; fs.clj passes paths as data, never through sh -c, and loads without cc
  (load-file "fs.clj")
  (let [T (str (fs/temp-dir) "/clove-fs-c2")
        evil (str T "/x$(touch " T "/pwned)")]
    (fs/create-dir T)
    (assert= [false false false] [(fs/directory? evil) (fs/regular-file? evil) (fs/exists? (str T "/pwned"))])
    (spit (str T "/a b.txt") "hi")
    (assert= true (fs/copy (str T "/a b.txt") (str T "/c'd.txt")))
    (assert= "hi" (slurp (str T "/c'd.txt")))
    (assert= false (fs/exists? (str T "/pwned")))
    (assert= true (fs/create-dir T))                    ; already there: still true
    (assert= ["a b.txt" "c'd.txt"] (vec (fs/list-dir T)))
    (assert= true (fs/regular-file? (str T "/a b.txt")))
    (sh "rm" "-rf" T))
;; claude.clj hands curl the API key in a 0600 header file, not in argv
  (let [T (str (fs/temp-dir) "/clove-claude-c5")
        curl (str T "/bin/curl")]
    (fs/create-dir (str T "/bin"))
    (spit curl (str "#!/bin/sh\n"
                    "printf '%s\\n' \"$@\" > \"$CLOVE_FAKE_OUT/argv\"\n"
                    "prev=\n"
                    "for a in \"$@\"; do\n"
                    "  if [ \"$prev\" = -H ]; then case \"$a\" in @*) f=\"${a#@}\"\n"
                    "    ls -l \"$f\" | cut -c1-10 > \"$CLOVE_FAKE_OUT/mode\"\n"
                    "    cat \"$f\" > \"$CLOVE_FAKE_OUT/hdr\"; echo \"$f\" > \"$CLOVE_FAKE_OUT/hdrpath\";; esac; fi\n"
                    "  prev=$a\n"
                    "done\n"))
    (sh "chmod" "+x" curl)
    (let [r (sh "env" (str "PATH=" T "/bin:" (System/getenv "PATH")) "ANTHROPIC_API_KEY=fake-key-c5"
                (str "CLOVE_FAKE_OUT=" T) (str (clove/exe-dir*) "/clove")
                "-e" "(require '[claude]) (#'claude/stream! {} identity) (println :ok)")]
      (assert= ":ok\n" (:out r))
      (assert= false (str/includes? (slurp (str T "/argv")) "fake-key-c5"))
      (assert= "x-api-key: fake-key-c5\n" (slurp (str T "/hdr")))
      (assert= "-rw-------\n" (slurp (str T "/mode")))
      (assert= false (fs/exists? (str/trim (slurp (str T "/hdrpath"))))))
    (sh "rm" "-rf" T))
;; clove bundle runs cc with an argument vector (paths with spaces) and
  ;; removes the generated .c whether or not cc succeeds
  (let [T (str (fs/temp-dir) "/clove-bundle-c10")
        exe (str (clove/exe-dir*) "/clove")]
    (fs/create-dir T)
    (spit (str T "/h.clj") "(println 1)")
    ;; a fake cc that records its arguments one per line
    (spit (str T "/cc") "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$(dirname \"$0\")/args\"\n")
    (sh "chmod" "+x" (str T "/cc"))
    (let [r (sh "env" "-u" "CLOVE_GC_STRESS" exe "bundle" (str "--cc=" T "/cc") (str T "/h.clj") (str T "/my app"))]
      (assert= 0 (:exit r))
      (assert= true (contains? (set (str/split-lines (slurp (str T "/args")))) (str T "/my app")))
      (assert= false (fs/exists? (str T "/my app.gen.c"))))
    (let [r (sh "env" "-u" "CLOVE_GC_STRESS" exe "bundle" "--cc=false" (str T "/h.clj") (str T "/my app"))]
      (assert= 1 (:exit r))
      (assert= false (fs/exists? (str T "/my app.gen.c"))))
    (sh "rm" "-rf" T))
  ;; clove update runs the fetched install.sh on the running binary's prefix
  (let [T (str (fs/temp-dir) "/clove-update test")
        exe (str T "/p/bin/clove")
        curl (str T "/fake/curl")
        update! (fn [body]
                  (spit curl (str "#!/bin/sh\n" body))
                  (sh "chmod" "+x" curl)
                  (sh "env" (str "PATH=" T "/fake:" (System/getenv "PATH")) exe "update"))]
    (sh "rm" "-rf" T)
    (sh "mkdir" "-p" (str T "/p/bin") (str T "/p/share/clove") (str T "/fake"))
    (sh "cp" (str (clove/exe-dir*) "/clove") exe)
    (assert= 1 (:exit (update! "echo 'echo ran'\n")))      ; no share/clove: not an install
    (spit (str T "/p/share/clove/clove.c") "")
    (let [r (update! "echo 'printf \"%s\\n\" \"$@\"; exit 7'\n")]
      (assert= 7 (:exit r))
      ;; clove resolves symlinks, and macOS's temp dir is behind one
      (assert= ["--prefix" (str/trim (:out (sh "sh" "-c" "cd \"$1\" && pwd -P" "sh" (str T "/p")))) "--update-from"] (vec (take 3 (str/split-lines (:out r))))))
    (assert= 1 (:exit (update! "echo 'echo ran'; exit 22\n")))   ; failed download runs nothing
    (assert= 1 (:exit (update! "exit 0\n")))
    (sh "rm" "-rf" T))
  ;; install.sh --update-from stops when the newest tag is not newer
  (let [T (str (fs/temp-dir) "/clove-update-from")
        run (fn [from]
              (sh "env" "-u" "CLOVE_VERSION" (str "PATH=" T ":" (System/getenv "PATH"))
                  "sh" (str T "/i") "--prefix" (str T "/p") "--update-from" from))]
    (sh "mkdir" "-p" T)
    (sh "cp" (str (clove/exe-dir*) "/install.sh") (str T "/i"))
    ;; tags come from git; the API and the source download both fail
    (spit (str T "/git") "#!/bin/sh\nprintf 'x refs/tags/v0.9.0\\nx refs/tags/v0.10.0\\n'\n")
    (spit (str T "/curl") "#!/bin/sh\nexit 22\n")
    (sh "chmod" "+x" (str T "/git") (str T "/curl"))
    (assert= [0 0 1] (mapv #(:exit (run %)) ["0.10.0" "0.11.0" "0.9.0"]))
    (assert= true (str/includes? (:out (run "0.10.0")) "up to date"))
    (sh "rm" "-rf" T))
  (assert= "true\n" (:out (sh "env" "PATH=/clove-no-such-dir" (str (clove/exe-dir*) "/clove")
                               "-e" "(require 'fs) (println (fs/directory? \"/\"))"))))
;; ── workstream B: evaluator, special forms, prelude ──
;; a later let binding of the same name must not change what earlier closures see
(assert= [1 [11 21] 1] [(let [x 1 f (fn [] x) x 2] (f)) (let [n 1 xs (map #(+ n %) [10 20]) n 100] (vec xs)) (let [[n] [1] g (fn [] n) [n] [2]] (g))])
(defn clove-b1 [] [(let [x 1 f (fn [] x) x 2 g (fn [] x) x 3] [(f) (g) x]) (let [n 1 xs (map #(+ n %) [10 20]) n 100] (vec xs))])
(assert= [[1 2 3] [11 21]] (do (clove-b1) (clove-b1)))
;; recur in a variadic arity binds the rest param directly
(defn clove-b2a [n & xs] (if (zero? n) xs (recur (dec n) (cons n xs))))
(defn clove-b2b [acc & more] (if more (recur (+ acc (first more)) (next more)) acc))
(assert= ['(1 2 3) 6 :done] [(clove-b2a 3) (clove-b2b 0 1 2 3) ((fn [& xs] (if (seq xs) (recur (next xs)) :done)) 1 2 3)])

;; lazy where Clojure is lazy (these hung on infinite input)
(assert= ['(0 1 2) 100000 [1 nil 3 2]] [(take 3 (distinct (range))) (count (distinct (range 100000))) (vec (distinct [1 nil 1 nil 3 2]))])
(assert= ['((0 1) (2 3)) '((0 1) (1 2)) '((0 1 2) (3 4 5)) '((0 1 2) (3 4 5) (6 :p))]
         [(take 2 (partition 2 (range))) (take 2 (partition 2 1 (range))) (take 2 (partition 3 3 [:p] (range))) (partition 3 3 [:p] (range 7))])
(assert= ['((0 1) (2 3)) '((1 2) (3))] [(take 2 (partition-all 2 (range))) (partition-all 2 [1 2 3])])
(assert= ['(1 2 3) "()" '([1 2] [3]) '(0 0 1) '(1 3 5)]
         [(take 3 (sequence (map inc) (range))) (pr-str (sequence (map inc) [])) (sequence (partition-all 2) [1 2 3])
          (take 3 (sequence (mapcat (fn [x] [x x])) (range))) (take 3 (eduction (map inc) (filter odd?) (range)))])
(assert= ['(:one 2) [:one 2] "()" '(1 2 1) '(1 2)]
         [(replace {1 :one} '(1 2)) (replace {1 :one} [1 2]) (pr-str (cycle [])) (take 3 (cycle [1 2])) (take 2 (first (split-with pos? (iterate inc 1))))])
;; butlast/take-last give nil, not (), when empty
(assert= [nil nil nil '(2 3) 2] [(butlast [1]) (take-last 0 [1 2]) (take-last 2 []) (take-last 2 [1 2 3])
                                (loop [xs [1 2 3] n 0] (if-let [b (butlast xs)] (recur b (inc n)) n))])
(assert= ["1,,2" "" 588889] [(str/join "," [1 nil 2]) (str/join "," []) (count (str/join "," (range 100000)))])
;; condp :>> passes the predicate's result to the fn
(assert= [3 :none "No matching clause: 3"] [(condp some [1 2] #{2} :>> inc :none) (condp some [1 2] #{5} :>> inc :none)
                                           (try (condp = 3 1 :a 2 :b) (catch IllegalArgumentException e (ex-message e)))])
;; namespaced map destructuring directives
(assert= [[1 2] 5 7 3 [1 nil]] [(let [{:a/keys [b c]} {:a/b 1 :a/c 2 :b 9}] [b c]) (let [{::keys [x]} {:user/x 5}] x)
                                (let [{:a/syms [b]} {'a/b 7}] b) (let [{:a/keys [b] :or {b 3}} {}] b)
                                (let [{:a/keys [b x/c]} {:a/b 1 :x/c 2}] [b c])])
;; small core mismatches
(assert= [nil nil {:a 1 :b 2} {:b 2} "()" '(0 0 0) "()" "()"]
         [(merge-with + nil nil) (merge-with +) (merge {:a 1} [:b 2]) (merge nil [:b 2]) (pr-str (flatten {:a 1}))
          (take 3 (range 0 10 0)) (pr-str (range 3 3 0)) (pr-str (drop-while odd? [1]))])

;; binding frames: bound-fn and get-thread-bindings see binding; push/pop share the stack
(def ^:dynamic *clove-b3* 1)
(assert= [2 2 10 5 1]
         [(let [f (binding [*clove-b3* 2] (bound-fn [] *clove-b3*))] (f))
          (binding [*clove-b3* 2] (some (fn [[k v]] (when (= (str k) "#'user/*clove-b3*") v)) (get-thread-bindings)))
          (with-bindings {(var *clove-b3*) 10} *clove-b3*)
          (do (push-thread-bindings {(var *clove-b3*) 5}) (let [v *clove-b3*] (pop-thread-bindings) v))
          *clove-b3*])
;; set! only on a thread-bound var; never on a local
(assert= [3 1 :root :local] [(binding [*clove-b3* 2] (set! *clove-b3* 3) *clove-b3*) *clove-b3*
                             (try (set! *clove-b3* 9) (catch Exception e :root))
                             (try ((fn [] (let [x 1] (set! x 2) x))) (catch Exception e :local))])
(when clove-test-coro?
  ;; a future conveys the caller's bindings; fibers don't clobber each other's
  (assert= 2 @(binding [*clove-b3* 2] (future (Thread/sleep 5) *clove-b3*)))
  (let [p (promise)
        f (future (binding [*clove-b3* 5] @p *clove-b3*))]
    (Thread/sleep 5)
    (assert= [5 7] (binding [*clove-b3* 7] (deliver p :go) [@f *clove-b3*]))
    (assert= 1 *clove-b3*)))
;; ── workstream A: numbers, reader, regex, printer, format ──
;; quot/rem/mod: MIN/-1 wrapped through SIGFPE; doubles and ratios were truncated to longs
(assert= "[-9223372036854775808 0 0 0]" (pr-str [(quot Long/MIN_VALUE -1) (rem Long/MIN_VALUE -1) (mod Long/MIN_VALUE -1) (Math/floorMod Long/MIN_VALUE -1)]))
(assert= "[3.0 0.0 1.5 0.5 0.5 -1.5 -3.0 1/2 1/2 1/6 3N 10N -1/3 -0.0]"
         (pr-str [(quot 7.5 2) (rem 10 2.5) (mod 7.5 2) (mod 0.5 1) (mod -7.5 2) (rem -7.5 2) (quot -7.5 2)
                  (rem 7/2 1) (mod -7/2 2) (mod 1/2 1/3) (quot 7/2 1) (quot 7/2 1/3) (mod 7 -2/3) (rem -0.0 2)]))
(assert= [:div :div :nan] (mapv #(try (%) (catch ArithmeticException _ :div) (catch Exception _ :nan))
                                [#(mod 5 0.0) #(quot 1/2 0) #(quot ##Inf 2)]))

;; bigint division is limb-wise (Knuth D), bigint parsing nine digits at a time
(assert= ["299999999999999999998888980000000000" "13715171559999999999" "-299999999999999999998888980000000000" "-13715171559999999999"]
         (map str [(quot 999999999999999999999999999999999999999999999999999999999999N 3333333333333333333345678N) (rem 999999999999999999999999999999999999999999999999999999999999N 3333333333333333333345678N) (quot -999999999999999999999999999999999999999999999999999999999999N 3333333333333333333345678N) (rem -999999999999999999999999999999999999999999999999999999999999N 3333333333333333333345678N)]))
(assert= 1312 (count (str (reduce + (map / (range 1 1500))))))

;; number tokens must parse whole: [12abc 3] used to read as [12 3]
(assert= [:err :err :err :err :err :err :err :err :err]
         (mapv #(try (read-string %) (catch Exception _ :err)) ["12abc" "1.2.3" "1e" "2r2" "37r1" "0x" "0xG" "1/-2" "3.14abc"]))
(assert= "[255N 9223372036854775808N -9223372036854775808 1208925819614629174706175N 10 1.0 100000.0]"
         (pr-str (mapv read-string ["0xFFN" "0x8000000000000000" "-0x8000000000000000" "0xffffffffffffffffffff" "2r1010" "1." "1.e5"])))
(assert= :err (try (bigint "12abc") (catch Exception _ :err)))

;; string escapes: a surrogate pair is one char, \u needs four digits, octal \012
(assert= ["😀" "\n" "A" "é"] [(read-string "\"\\uD83D\\uDE00\"") (read-string "\"\\012\"") (read-string "\"\\101\"") (read-string "\"\\u00e9\"")])
(assert= [:err :err :err :err] (mapv #(try (read-string %) (catch Exception _ :err)) ["\"\\u004\"" "\"\\400\"" "\\o400" "\"\\08\""]))
;; a trailing #_ reads as nothing; read-string takes an opts map
(assert= 1 (load-string "1 #_2"))
(assert= nil (read-string "#_ 1"))
(assert= [:x 3] [(read-string {:eof :x} "") (read-string {:read-cond :allow} "3")])
;; deep nesting inside a future (1 MiB fiber stack) is a catchable error, not a segfault
;; (futures need coroutines; without them the try would pass for the wrong reason)
(when clove-test-coro?
  (assert= :so (try @(future (read-string (apply str (repeat 3000 "[")))) (catch Throwable _ :so)))
  (assert= :so (try @(future (pr-str (reduce (fn [a _] [a]) [] (range 100000)))) (catch Throwable _ :so)))
  (assert= 30000 @(future (count (re-find #"\w+" (apply str (repeat 30000 "a")))))))
;; #() finds % inside a set literal and past 254 forms
(assert= #{5} (#(do #{%}) 5))
;; regex: single-char loops iterate (no per-char recursion or budget)
(assert= [1000000 700000] [(count (re-matches #".*" (apply str (repeat 1000000 "a")))) (count (re-find #"\w+" (apply str (repeat 700000 "a"))))])
;; regex: negated shorthands in classes, unknown escapes throw, Java escapes and anchors
(assert= [["" "1" "2"] ", " "ab"] [(str/split "a1b2" #"[\D]") (re-find #"[\W]+" "ab, cd") (re-find #"[\S]+" "  ab cd")])
(assert= [:err :err :err] (mapv #(try (re-pattern %) (re-find (re-pattern %) "y") (catch Exception _ :err)) ["\\y" "(?z)a" "(?<1>a)b"]))
(assert= ["a.b**" nil "ab" nil "ab" "ab" "ABC" "θηα" 100]
         [(re-find #"\Qa.b*\E+" "a.b**x") (re-find #"\Qa.b\E" "axb") (re-find #"\Aab" "ab") (re-find #"ab\z" "ab\n")
          (re-find #"ab\Z" "ab\n") (re-find #"ab$" "ab\n") (re-find #"\x41\u0042\0103" "ABC") (re-find #"[αβγδεζηθ]+" "xθηα")
          (count (re-find #"a{100}" (apply str (repeat 150 "a"))))])
(assert= '[("héllo" "wörld" "日本") ("B" "É") ("12" "3") ("h" "llo")]
         [(re-seq #"\p{L}+" "héllo wörld 123 日本") (re-seq #"\p{Lu}" "aBcÉd") (re-seq #"\p{N}+" "a12b3") (re-seq #"\p{Alpha}+" "héllo")])
(assert= ["Ab" nil "]a]" "bc" '("h" "ll" "w" "rld") nil nil nil ["2024-03" "2024" "03"] nil nil]
         [(re-find #"(?i:a)b" "Ab") (re-find #"(?i:a)b" "AB") (re-find #"[]a]+" "]a]b") (re-find #"[^]a]+" "]a]bc")
          (re-seq #"[a-z&&[^aeiou]]+" "hello world") (re-find #"a++a" "aaa") (re-find #"(?>a+)a" "aaa") (re-find #"(ab)*+ab" "ababab")
          (re-find #"(?<year>\d{4})-(?<m>\d\d)" "on 2024-03-05") (re-find #"a.b" "a\rb") (re-find #"\1(a)" "aa")])
;; printing keeps bytes after a NUL, and escapes \b \f like the JVM
(assert= [3 5 "\"\\b\\f\""] [(count (str "a" (char 0) "b")) (count (pr-str (str "a" (char 0) "b"))) (pr-str "\b\f")])

;; format: widths and precision count codepoints, nil is "null", %d wants an integer
(assert= ["    é|" "日本  |" "é|" "  é|" "null" " null|" "日本    |"]
         [(format "%5s|" "é") (format "%-4s|" "日本") (format "%.1s|" "é") (format "%3c|" \é) (format "%s" nil) (format "%5s|" nil) (format "%-6.2s|" "日本語")])
(assert= [:err :err :err] (mapv #(try (format "%d" %) (catch Exception _ :err)) [2.0 1/2 \a]))
;; Math/round saturates and rounds exactly; max/min let NaN win; parse-double is Double/parseDouble
(assert= [9223372036854775807 9223372036854775807 0 0 -2 3 -9223372036854775808]
         [(Math/round 1e19) (Math/round 1e20) (Math/round 0.49999999999999994) (Math/round ##NaN) (Math/round -2.5) (Math/round 2.5) (Math/round -1e20)])
(assert= "[##NaN ##NaN ##NaN ##NaN 2.0 2 1.0 1]" (pr-str [(max ##NaN 1) (max 1 ##NaN) (min ##NaN 1) (max 1 2 ##NaN 3) (max 1 2.0) (max 2 1.0) (min 1 1.0) (max 1.0 1)]))
(assert= "(nil nil ##NaN ##Inf 8.0 1.5 1.5 0.5 5.0 nil nil)"
         (pr-str (map parse-double ["inf" "nan" "NaN" "Infinity" "0x1p3" " 1.5 " "1.5f" ".5" "5." "0x10" "1_0"])))
(assert= [:err :err] [(try (char -1) (catch Exception _ :err)) (try (nth [1 2] 9.223372036854775807E18) (catch Exception _ :err))])
;; ── workstream D: GC, coroutines, equality/hash/interning, vectors, sorted colls ──
;; strings compare, hash and intern by their full length, NUL bytes included
(assert= [false 2 -1] (let [a (str "a" (char 0) "b") b (str "a" (char 0) "c")] [(= a b) (count #{a b}) (compare a b)]))
(assert= false (= "" (str (char 0))))
(assert= [false false] [(= (keyword (str "a" (char 0) "b")) (keyword (str "a" (char 0) "c")))
                        (= (symbol (str "a" (char 0) "b")) (symbol (str "a" (char 0) "c")))])
;; doubles hash by bits (no UB cast for NaN/Inf/huge); 0.0 and -0.0 are = so hash alike
(assert= [5 true true] [(count (hash-set 1e300 ##NaN ##Inf 0.0 -0.0 1.0)) (= (hash 0.0) (hash -0.0)) (= (hash 1) (hash 1N))])
;; intern tables grow: many distinct keywords stay distinct and identical to themselves
(assert= 50000 (count (set (map #(keyword (str "kw-d-" %)) (range 50000)))))
(assert= true (identical? (keyword "kw-d-49999") :kw-d-49999))
;; map/set hash and = walk entries without building lists
(assert= [true true false] [(= (hash (zipmap (range 100) (range 100))) (hash (into {} (map vector (range 100) (range 100)))))
                            (= (set (range 100)) (set (reverse (range 100))))
                            (= (zipmap (range 100) (range 100)) (assoc (zipmap (range 100) (range 100)) 5 6))])
;; vector seqs are chunked lazy walks and subvec is an O(1) slice
(let [v (vec (range 100))]
  (assert= [[3 4 5 6] '(95 96 97 98 99) [1 2 :x] [:y 2] [1 2] [15 16 17 18 19] {:a 1} 70 49]
           [(subvec v 3 7) (seq (subvec v 95)) (conj (subvec v 1 3) :x) (assoc (subvec v 1 3) 0 :y)
            (pop (subvec v 1 4)) (subvec (subvec v 10 90) 5 10) (meta (with-meta (subvec v 1 3) {:a 1}))
            (nth (subvec v 40 80) 30) (peek (subvec v 1 50))])
  (assert= [true true true 100 true true] [(= (subvec v 1 4) [1 2 3]) (= (hash (subvec v 1 4)) (hash [1 2 3]))
                                           (seq? (seq v)) (count (seq v)) (= (seq v) v) (= (hash (seq v)) (hash v))])
  (assert= [1 2 9] (persistent! (conj! (transient (subvec v 1 3)) 9)))
  (assert= :ioobe (try (subvec v 5 101) (catch IndexOutOfBoundsException e :ioobe))))
(assert= :done (loop [v (vec (range 20000))] (if (seq v) (recur (subvec v 1)) :done)))
;; seq consumers past the first 32-element chunk of a vector
(assert= [true 500 499500 99 1000 '(40 41 42) 99 70]
         [(= (map inc (vec (range 1000))) (map inc (range 1000))) (count (filter odd? (vec (range 1000))))
          (apply + (vec (range 1000))) (let [[a & r] (vec (range 100))] (count r)) (count (into #{} (vec (range 1000))))
          (take 3 (drop 40 (vec (range 100)))) (last (vec (range 100))) (nth (seq (vec (range 100))) 70)])
(assert= true (= (hash (cons 1 (lazy-seq [2]))) (hash [1 2])))
;; sorted seqs walk lazily; subseq/rsubseq seek to the bound
(let [s (into (sorted-set) (range 100000))]
  (assert= [5000 4999 '(3 4 5) '(99999 99998)] [(first (subseq s >= 5000)) (first (rsubseq s < 5000))
                                                (take 3 (subseq s > 2)) (take 2 (rseq s))]))
(assert= ['(3 4 5) '(2 3) '(3 2 1) '(4 3 2) '([1 :a] [2 :b]) '(3 2 1) nil]
         [(subseq (sorted-set 1 2 3 4 5) > 2) (subseq (sorted-set 1 2 3 4 5) >= 2 < 4)
          (rsubseq (sorted-set 1 2 3 4 5) < 4) (rsubseq (sorted-set 1 2 3 4 5) > 1 <= 4)
          (subseq (sorted-map 1 :a 2 :b 3 :c) <= 2) (rseq (sorted-set 3 1 2)) (rseq (sorted-set))])
;; the heap shrinks after a big structure is dropped (Linux: read VmRSS).
;; Runs in a fresh process: inside the suite the GC threshold depends on
;; everything allocated before, so whether a block gets released was luck.
;; Skipped under ASan (ASAN_OPTIONS is always set there): its quarantine holds
;; freed malloc memory, so RSS does not fall.
(when (and (= :linux (clove/os*)) (not (System/getenv "CLOVE_GC_STRESS"))
           (not (System/getenv "ASAN_OPTIONS")))
  (assert= "true\n"
           (:out (sh (str (clove/exe-dir*) "/clove") "-e"
                     (str "(let [rss (fn [] (parse-long (second (re-find #\"VmRSS:\\s+(\\d+)\" (slurp \"/proc/self/status\")))))"
                          "      big (atom (vec (range 5000000))) before (rss) hb (clove/heap-bytes*)]"
                          "  (reset! big nil) (dotimes [_ 4] (gc) (count (vec (range 1000))))"
                          "  (prn (and (< (clove/heap-bytes*) (quot hb 4)) (< (rss) (quot (* 3 before) 4)))))")))))
(when clove-test-coro?
  ;; deep = inside a coroutine stops with StackOverflowError instead of corrupting the heap
  (let [v (reduce (fn [a _] [a]) [] (range 100000))
        c (coro/new (fn [] (let [w (reduce (fn [a _] [a]) [] (range 100000))]
                             (try (= w v) (catch StackOverflowError e :so)))))]
    (assert= :so (coro/resume c)))
  ;; finished coroutines release their stacks right away
  (dotimes [i 3000] (coro/resume (coro/new (fn [] i))))
  (assert= 6 (coro/resume (coro/new (fn [] (* 2 3)))))
  ;; the fiber ready queue pops in O(1) and keeps FIFO order
  (let [fs (doall (for [i (range 5000)] (future (* i 2))))]
    (assert= 24995000 (reduce + (map deref fs))))
  (let [order (atom [])]
    (run! deref (doall (for [i (range 5)] (future (swap! order conj i)))))
    (assert= [0 1 2 3 4] @order)))
;; ── workstream G: heap retention ──
(assert= nil (System/gc))
;; Fresh processes, so the collector state does not depend on the suite.
;; clove/heap-bytes* is what the collector has mapped; RSS bounds are looser
;; (Linux only, not under ASan, whose quarantine holds freed memory).
(when-not (System/getenv "CLOVE_GC_STRESS")
  (let [run (fn [src] (try (read-string (:out (sh (str (clove/exe-dir*) "/clove") "-e" src)))
                           (catch Exception _ (vec (repeat 4 Long/MAX_VALUE)))))  ; fails every check
        rss? (and (= :linux (clove/os*)) (not (System/getenv "ASAN_OPTIONS")))
        rss "(fn [] (if (= :linux (clove/os*)) (parse-long (second (re-find #\"VmRSS:\\s+(\\d+)\" (slurp \"/proc/self/status\")))) 0))"]
    ;; one (gc) after dropping a 5M-element vector gives its blocks back
    ;; (stale words in the collector's own frame used to pin it)
    (let [[h0 h1 r0 r1] (run (str "(let [rss " rss " big (atom (vec (range 5000000)))"
                                  "      h0 (clove/heap-bytes*) r0 (rss)]"
                                  "  (reset! big nil) (gc)"
                                  "  (prn [h0 (clove/heap-bytes*) r0 (rss)]))"))]
      (assert= true (< h1 (quot h0 4)))
      (when rss? (assert= true (< r1 (quot r0 2)))))
    ;; after a churn-heavy phase, light allocation shrinks the heap on its
    ;; own, closures' env blocks included (no explicit gc). The churn runs
    ;; deep in the stack so no stale word in the shallow frames pins a list.
    (let [[h0 h1 r1] (run (str "(let [rss " rss
                               "      deep (fn deep [n f] (if (zero? n) (f) (let [r (deep (dec n) f)] r)))"
                               "      h0 (deep 20 (fn [] (dotimes [_ 40] (count (doall (map inc (range 300000)))))"
                               "                        (clove/heap-bytes*)))]"
                               "  (dotimes [i 3000000] (vector i))"
                               "  (prn [h0 (clove/heap-bytes*) (rss)]))"))]
      ;; the churn peak itself varies run to run (130-500 MB here, with GC
      ;; timing), so assert that it shrank and where it settled, not a ratio
      (assert= true (< h1 h0))
      ;; where it settles depends on stale stack words the conservative scan
      ;; sees: ASan's bigger frames and the Windows build (no mmap'd blocks)
      ;; keep more, so the absolute bound is checked on plain Linux only
      (when rss? (assert= true (< h1 (* 100 1024 1024))))
      (when rss? (assert= true (< r1 (* 200 1024)))))
    ;; a loop with a tiny live set keeps a small heap (it grew to ~500 MB)
    (let [[r h] (run (str "(let [r (loop [i 0 acc 0] (if (< i 5000000) (recur (inc i) (+ acc i)) acc))]"
                          "  (prn [r (clove/heap-bytes*)]))"))]
      (assert= 12499997500000 r)
      (assert= true (< h (* 100 1024 1024))))))

;; ── argv spawning round-trips awkward arguments on every platform ──
;; On Windows clove/proc* builds a CreateProcess command line, so quotes,
;; trailing backslashes, % and & must survive MSVCRT parsing, and nothing
;; may reach cmd.exe.
(let [f "clove-argv-roundtrip.clj"
      args ["a b" "c\"d" "e\\" "f\\\"g" "%PATH%" "x & y" "" "tab\there" "^caret|pipe<>"]]
  (spit f "(prn (vec *command-line-args*))")
  (try
    (let [r (apply sh (str (clove/exe-dir*) "/clove") f args)]
      (assert= [0 (pr-str args)]
               [(:exit r) (clojure.string/trim-newline (clojure.string/replace (:out r) "\r" ""))]))
    (finally (clove/file-op* :delete f))))
;; ── workstream E: reader metadata as data, failed-future deref ──
;; the reader attaches ^meta to the form; it is no longer a (with-meta ..) call
(assert= [{:k true} {:k true} {:m true} {:a 1} {:k true}]
         [(meta (read-string "^:k [a]")) (meta '^:k [a]) (meta (first (read-string "[^:m {}]")))
          (select-keys (meta '^{:a 1} (x y)) [:a]) (meta '^:k ())])
(assert= '[x {:tag String} {:tag "s"} {:param-tags [a b]} {:a 1 :b true} {:k true}]
         [(read-string "^:k x") (meta (read-string "^String x")) (meta (read-string "^\"s\" x"))
          (meta (read-string "^[a b] x")) (meta (read-string "^{:a 1} ^{:a 2 :b true} x"))
          (meta (read-string "#^:k [1]"))])
(assert= [:err :err] [(try (read-string "^:k 1") (catch Exception _ :err))
                      (try (read-string "^1 x") (catch Exception _ :err))])
(assert= '{:a (+ 1 2)} (meta '^{:a (+ 1 2)} [1]))
;; literals evaluate their metadata; the bytecode VM path agrees
(assert= [{:x 3} {:kw true} {:k true} {:k true} {:x 1} nil]
         [(meta ^{:x (+ 1 2)} [1]) (meta ^:kw [1]) (meta ^:k #{1}) (meta ^:k {:a 1})
          (meta ^{:x 1} []) (meta [])])
(let [f (fn [i] [(meta ^{:i i} [i]) (meta ^{:i i} {:a i}) (meta ^{:i i} #{i})])]
  (assert= [[{:i 0} {:i 0} {:i 0}] [{:i 1} {:i 1} {:i 1}]] [(f 0) (f 1)]))
(defn e-vec-meta [n] (loop [i 0 acc []] (if (< i n) (recur (inc i) (conj acc (meta ^{:i i} [i]))) acc)))
(assert= [{:i 0} {:i 1} {:i 2}] (e-vec-meta 3))
(assert= {:x 3} (eval (read-string "(meta ^{:x (+ 1 2)} [1])")))
(assert= [nil {:foo true} {:a 2}] [(meta ^:k (list 1 2)) (meta ^:foo (fn [] 1)) (meta ^{:a (+ 1 1)} (fn foo [] 1))])
(defn e-fn-meta [] (meta ^{:v (+ 1 2)} (fn [] 1)))
(assert= [{:v 3} {:v 3}] [(e-fn-meta) (e-fn-meta)])
;; syntax-quote carries metadata; macros see the form's metadata
(assert= [{:k true} {:k true} {:h true} {:n 3}]
         [(meta `^:k [a]) (meta `^:k a) (meta (second `(a ^:h b))) (let [n 3] (meta `^{:n ~n} [n]))])
(defmacro e-meta-of [x] (meta x))
(assert= [{:k true} {:a 1} {:k true}] [(e-meta-of ^:k [1]) (e-meta-of ^{:a 1} {}) (e-meta-of ^:k sym)])
;; ^meta on a call form merges with the reader's :line, which &form still sees
(defmacro e-where [] [(integer? (:line (meta &form))) (:k (meta &form))])
(assert= [[true nil] [true true]] [(e-where) ^:k (e-where)])
(defmacro e-hinted [t] `(let [~(with-meta 'y {:tag t}) 1] ~'y))
(assert= 1 (e-hinted long))
;; def evaluates the name's metadata
(def ^{:doc (str "a" "b")} e-doc-x 1)
(def ^{:arglists '([x])} e-arg-f (fn [x] x))
(def ^{:test (fn [] :t)} e-test-v 1)
(def ^:dynamic *e-dyn* 1)
(assert= ["ab" '([x]) :t 2] [(:doc (meta #'e-doc-x)) (:arglists (meta #'e-arg-f))
                             ((:test (meta #'e-test-v))) (binding [*e-dyn* 2] *e-dyn*)])
(assert= 1 (eval (read-string "(do (def ^{:test (fn [] 1)} e-test-w 1) ((:test (meta #'e-test-w))))")))
(defn ^:private e-priv [] 1)
(defn- e-priv2 [] 2)
(defn e-hint "d" {:added "1.0"} ^long [^long x ^String s] (+ x (count s)))
(assert= [true true "1.0" "d" 3] [(:private (meta #'e-priv)) (:private (meta #'e-priv2))
                                  (:added (meta #'e-hint)) (:doc (meta #'e-hint)) (e-hint 1 "ab")])
(defmacro e-defpriv [n] `(defn ~(vary-meta n assoc :private true) [] 1))
(e-defpriv e-priv3)
(assert= true (:private (meta #'e-priv3)))
(assert= [7 {:tag 'double}] [((^:once fn* [] 7)) (meta (first (second (read-string "(fn [^double x] x)"))))])
(deftype ECnt [^:unsynchronized-mutable n ^long k]
  clojure.lang.IDeref (deref [_] (set! n (+ n k)) n))
(defrecord EPt [^double x ^double y])
(assert= [2 4 1.0] (let [c (ECnt. 0 2)] [@c @c (:x (->EPt 1.0 2.0))]))
(defmulti ^:no-doc e-mm (fn [x] x))
(defmethod e-mm 1 [_] :one)
(assert= :one (e-mm 1))
(ns e.meta-ns {:doc "x"})
(ns ^{:doc "y"} e.meta-ns2)
(defn e-g [] 2)
(ns user)
(assert= 2 (e.meta-ns2/e-g))
;; deref of a failed future throws an ExecutionException wrapping the original
(when clove-test-coro?
  (assert= [:ee "clojure.lang.ExceptionInfo: x {:a 1}" {:a 1} nil]
           (try @(future (throw (ex-info "x" {:a 1})))
                (catch clojure.lang.ExceptionInfo e :wrong)
                (catch java.util.concurrent.ExecutionException e
                  [:ee (ex-message e) (ex-data (ex-cause e)) (ex-data e)])))
  (assert= "java.util.concurrent.ExecutionException: clojure.lang.ExceptionInfo: x {}"
           (try @(future (throw (ex-info "x" {}))) (catch Throwable e (str e))))
  (assert= ["java.lang.IllegalStateException: bad" true]
           (try (deref (future-call #(throw (IllegalStateException. "bad"))) 1000 :to)
                (catch Exception e [(ex-message e) (instance? IllegalStateException (ex-cause e))])))
  (assert= :exc (try @(future (throw (Error. "err"))) (catch Exception e :exc)))
  (assert= [:ee :ee] (let [f (future (/ 1 0))]
                       [(try @f (catch java.util.concurrent.ExecutionException e :ee))
                        (try @f (catch java.util.concurrent.ExecutionException e :ee))]))
  (assert= :ee (try (doall (pcalls #(throw (ex-info "pc" {}))))
                    (catch java.util.concurrent.ExecutionException e :ee)))
  ;; promise, delay and agents are unchanged: no wrapping
  (assert= "d" (try @(delay (throw (ex-info "d" {}))) (catch clojure.lang.ExceptionInfo e (ex-message e))))
  (let [a (agent 0)]
    (send a (fn [_] (throw (ex-info "ag" {:z 1}))))
    (Thread/sleep 20)
    (assert= {:z 1} (ex-data (agent-error a)))))
(assert= "clojure.lang.ExceptionInfo: p {:x 1}"
         (try (doall (pmap (fn [x] (throw (ex-info "p" {:x x}))) [1 2]))
              (catch java.util.concurrent.ExecutionException e (ex-message e))))
(assert= [2 3] (pmap inc [1 2]))
;; ── workstream F: map/set update speed, real transients ──
;; big maps keep insertion order through value replacement, dissoc, compaction
(let [m (zipmap (range 20) (range 20))]
  (assert= "{0 0, 1 1, 2 2, 3 3, 4 4, 5 :x, 6 6, 7 7, 8 8, 9 9, 10 10, 11 11, 12 12, 13 13, 14 14, 15 15, 16 16, 17 17, 18 18, 19 19}"
           (pr-str (assoc m 5 :x)))
  (assert= [0 1 2 4 6 7 8 9 10 11 12 13 14 15 16 17 18 40] (keys (assoc (dissoc m 3 5 19) 40 1)))
  (assert= [0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19] (keys (dissoc (assoc m 30 1) 30))))
(let [m (reduce #(dissoc (assoc %1 (+ %2 1000) %2) %2) (zipmap (range 100) (range 100)) (range 100))]
  (assert= (range 1000 1100) (keys m))
  (assert= true (= m (zipmap (range 1000 1100) (range 100)))))
;; transient builds iterate exactly like persistent ones
(let [xs (map (fn [i] [(mod (* i 7919) 5003) i]) (range 20000))
      p (reduce (fn [m [k v]] (assoc m k v)) {} xs)
      t (persistent! (reduce (fn [t [k v]] (assoc! t k v)) (transient {}) xs))]
  (assert= 5003 (count t))
  (assert= (seq p) (seq t)))
(let [ks (concat (range 3000) (map str (range 500)) (map keyword (map str (range 500))) [nil 1.5 2N [1 2] {:a 1} #{3}])]
  (assert= (seq (reduce conj #{} ks)) (seq (persistent! (reduce conj! (transient #{}) ks))))
  (assert= (seq (reduce conj #{} ks)) (seq (into #{} ks)))
  (assert= (seq (reduce disj (set ks) (take 2000 ks)))
           (seq (persistent! (reduce disj! (transient (set ks)) (take 2000 ks))))))
(assert= {0 143, 7 143, 1 143, 4 143, 13 143, 6 143, 3 143, 12 143, 2 143, 11 142, 9 143, 5 142, 10 143, 8 142}
         (frequencies (map #(mod (* % 3) 14) (range 1999))))
(assert= (reduce (fn [m x] (assoc m x (inc (get m x 0)))) {} (map #(mod (* % 31) 97) (range 3000)))
         (frequencies (map #(mod (* % 31) 97) (range 3000))))
(assert= "{1 [1 3 5], 0 [2 4]}" (pr-str (group-by #(mod % 2) [1 2 3 4 5])))
;; the source map is untouched by edits to its transient
(let [m (zipmap (range 40) (range 40)) t (transient m)]
  (dotimes [i 40] (assoc! t i (- i)))
  (dissoc! t 7)
  (assert= (range 40) (vals m))
  (assert= (map - (remove #{7} (range 40))) (vals (persistent! t))))
(let [t (transient {:a 1})]
  (assoc! t :b 2 :c 3)
  (assert= [3 1 2 3 true nil 9] [(count t) (get t :a) (t :b) (:c t) (contains? t :b) (t :zz) (get t :zz 9)])
  (assert= "{:a 1, :b 2, :c 3}" (pr-str (persistent! t)))
  (assert= :threw (try (assoc! t :d 4) (catch Throwable e :threw)))
  (assert= :threw (try (get t :a) (catch Throwable e :threw))))
(let [t (transient #{1 2 3})]
  (disj! t 2 3) (conj! t 9)
  (assert= [2 9 false] [(count t) (t 9) (contains? t 2)])
  (assert= #{1 9} (persistent! t)))
(assert= [false false] [(map? (transient {})) (set? (transient #{}))])
(assert= :threw (try (dissoc! (transient #{1}) 1) (catch Exception e :threw)))
(assert= :threw (try (disj! (transient {1 1}) 1) (catch Exception e :threw)))
(assert= :threw (try (assoc! (transient #{}) 1 1) (catch Exception e :threw)))
(assert= "{:a 1, :b 2}" (pr-str (persistent! (conj! (transient {}) {:a 1 :b 2}))))
(assert= {:x 0} (persistent! (conj! (transient {:x 0}) nil)))
(assert= nil (meta (persistent! (transient (with-meta {:a 1} {:m 1})))))
(assert= {:m 1} (meta (into (with-meta {} {:m 1}) [[:a 1]])))
(assert= {:m 1} (meta (into (with-meta #{} {:m 1}) (map inc) [1])))
(assert= {:m 1} (meta (update-vals (with-meta {:a 1} {:m 1}) inc)))
;; records stay records through into
(defrecord WsfPoint [x y])
(assert= true (record? (into (->WsfPoint 1 2) {:x 5})))
;; one transient dissoc'd far past its count compacts and keeps going
(let [t (transient (zipmap (range 100) (range 100)))]
  (doseq [i (range 1000)] (dissoc! t i) (assoc! t (+ i 100) i))
  (let [p (persistent! t)]
    (assert= 100 (count p))
    (assert= (range 1000 1100) (keys p))))
;; update/fnil/update-in/assoc-in arities, as on the JVM
(assert= {:a 6} (update {:a 1} :a + 2 3))
(assert= {:a 15} (update {:a 1} :a + 2 3 4 5))
(assert= 3 ((fnil + 1 2) nil nil))
(assert= 6 ((fnil + 1 2 3) nil nil nil))
(assert= {nil 1} (update-in {} [] (fnil inc 0)))
(assert= {:a {:b 3}} (update-in {:a {:b 1}} [:a :b] + 2))
(assert= {:a {:b {:c 1}}} (assoc-in nil [:a :b :c] 1))
(assert= [[1 9]] (assoc-in [[1 2]] [0 1] 9))
;; a set's conj of an equal element keeps the one already there
(assert= "#{1}" (pr-str (persistent! (conj! (transient #{1}) 1N))))
(assert= "#{1}" (pr-str (conj #{1} 1N)))

;; ── workstream H: call path, native update fns, stale stack words ──
(assert= [nil nil 1 nil 2] [(first []) (next []) (first [1]) (next [1]) (first (next [1 2]))])
(assert= "(2 3)" (pr-str (next [1 2 3])))
(assert= {:a 2} (update {:a 1} :a inc))
(assert= {:a nil} (update {} :a identity))
(assert= [1 3] (update [1 2] 1 inc))
(assert= {:a [1 {:b 2}]} (update-in {:a [1 {:b 1}]} [:a 1 :b] inc))
(assert= {:a {:b 1}} (update-in {} '(:a :b) (fnil inc 0)))
(assert= {nil 5} (assoc-in {} [] 5))
(assert= :threw (try (update-in 5 [:a] inc) (catch Exception _ :threw)))
;; a macro defined after the fn that uses it: the compiled body falls back
(declare wsh-m)
(defn wsh-f [x] (wsh-m x))
(defmacro wsh-m [x] `(let [y# ~x] (fn [] (* 2 y#))))
(let [gs (doall (for [i (range 500)] (wsh-f i)))]
  (System/gc)
  (dotimes [_ 3] (vec (range 20000)))
  (assert= 249500 (reduce + (map #(%) gs))))
;; recur into a variadic arity, multi-arity dispatch, arity errors
(defn wsh-vr [n & xs] (if (zero? n) (count xs) (recur (dec n) (cons n xs))))
(assert= 10000 (wsh-vr 10000))
(defn wsh-vr2 [n & [a b]] (if (zero? n) [a b] (recur (dec n) [n a])))
(assert= [1 2] (wsh-vr2 5000))
(defn wsh-multi ([] 0) ([a] a) ([a b] (+ a b)) ([a b & more] (apply wsh-multi (+ a b) more)))
(assert= [0 1 3 15] [(wsh-multi) (wsh-multi 1) (wsh-multi 1 2) (wsh-multi 1 2 3 4 5)])
(defn wsh-ff ([a] a) ([a b c] c))
(assert= :threw (try (wsh-ff 1 2) (catch Exception _ :threw)))
(assert= [3 [1 2]] (let [f (fn [a b & r] [(+ a b) (vec r)])] [(first (f 1 2)) (second (f 0 0 1 2))]))
;; a self-referential lazy seq still realizes through the forwarding chain
(def wsh-fib (lazy-cat [0 1] (map + wsh-fib (rest wsh-fib))))
(assert= 23416728348467685 (nth wsh-fib 80))
(assert= [0 2 4 6 8] (take 5 (filter even? (iterate inc 0))))
;; dead data reachable only from stale stack words is released.
;; With clang, apply's frame used to sit between `first` and its native and
;; hold the iterate head in a slot it never wrote.
(when-not (System/getenv "CLOVE_GC_STRESS")
  (let [run (fn [src] (try (read-string (:out (sh (str (clove/exe-dir*) "/clove") "-e" src)))
                           (catch Exception _ nil)))]
    ;; the loop's locals and the transient's tail used to pin the vector
    (assert= true (< 3000000 (or (run (str "(let [big (atom (loop [v (transient []) i 0]"
                                           "  (if (< i 3000000) (recur (conj! v i) (inc i)) (persistent! v))))]"
                                           "  (gc) (reset! big nil) (prn (gc)))"))
                                 0)))
    ;; the realized prefix of an iterate before the first match (1 GB before)
    (let [[x h] (run (str "(let [h (atom nil)"
                          "      x (first (filter #(do (when (= % 3000000) (gc) (reset! h (clove/heap-bytes*)))"
                          "                            (= % 3000000))"
                          "                       (iterate inc 0)))]"
                          "  (prn [x @h]))"))]
      (assert= 3000000 x)
      (assert= true (< (or h Long/MAX_VALUE) (* 100 1024 1024))))
    ;; the same inside a compiled fn body: a returned call's frame (filter's
    ;; leaf frame binding the iterate head) under `first`, and recur's slot
    ;; pointer into the loop's last frame
    (assert= true (< 3000000 (or (run (str "(defn f [] (let [big (atom (loop [v (transient []) i 0]"
                                           "  (if (< i 3000000) (recur (conj! v i) (inc i)) (persistent! v))))]"
                                           "  (gc) (reset! big nil) (gc)))"
                                           "(prn (f))"))
                                 0)))
    (let [[x h] (run (str "(defn f [] (let [h (atom nil)"
                          "      x (first (filter #(do (when (= % 3000000) (gc) (reset! h (clove/heap-bytes*)))"
                          "                            (= % 3000000))"
                          "                       (iterate inc 0)))]"
                          "  [x @h]))"
                          "(prn (f))"))]
      (assert= 3000000 x)
      (assert= true (< (or h Long/MAX_VALUE) (* 100 1024 1024))))))
;; ── workstream I: idle collection, map/set builders ──
;; A program that churns and then blocks gives its heap back without (gc):
;; sleeping, and waiting on read-line from a pipe nobody has written to yet.
(when-not (System/getenv "CLOVE_GC_STRESS")
  (let [exe (str (clove/exe-dir*) "/clove")
        churn (fn [wait]
                (str "(let [deep (fn deep [n f] (if (zero? n) (f) (let [r (deep (dec n) f)] r)))"
                     "      h0 (deep 20 (fn [] (dotimes [_ 40] (count (doall (map inc (range 300000)))))"
                     "                    (clove/heap-bytes*)))]"
                     wait
                     "  (prn [h0 (clove/heap-bytes*)]))"))
        parse (fn [r] (try (read-string (:out r)) (catch Exception _ [0 Long/MAX_VALUE])))
        small? (and (= :linux (clove/os*)) (not (System/getenv "ASAN_OPTIONS")))
        check (fn [[h0 h1]]
                (assert= true (< h1 h0))
                (when small? (assert= true (< h1 (* 100 1024 1024)))))]
    (check (parse (sh exe "-e" (churn "(Thread/sleep 50)"))))
    (when clove-test-unix?
      (let [f "clove-idle-rl.clj" ready "clove-idle-rl.ready"]
        (spit f (churn (str "(spit \"" ready "\" \"\") (read-line)")))
        (try
          ;; the writer holds the line back until the reader is waiting
          (check (parse (sh "sh" "-c" (str "rm -f " ready "; (while [ ! -e " ready " ]; do sleep 0.02; done;"
                                           " sleep 0.2; echo x) | '" exe "' " f))))
          (finally (clove/file-op* :delete f) (clove/file-op* :delete ready)))))))

;; frequencies and group-by are natives over a transient map
(assert= "{1 2, 2 1}" (pr-str (frequencies [1 1N 2])))
(assert= "{1 [\"a\" \"c\"], 2 [\"bb\"], 0 [nil]}" (pr-str (group-by count ["a" "bb" "c" nil])))
(assert= [{} {} {\a 2 \b 1}] [(frequencies nil) (group-by identity nil) (frequencies "aba")])
(assert= (range 25) (keys (frequencies (map #(mod % 25) (range 1000)))))
(assert= (repeat 25 40) (vals (frequencies (map #(mod % 25) (range 1000)))))
(let [g (group-by #(mod % 30) (range 3000))]
  (assert= (range 30) (keys g))
  (assert= [true 100 (range 7 3000 30)] [(every? vector? (vals g)) (count (g 5)) (g 7)])
  (assert= "[0 30]" (pr-str (subvec (g 0) 0 2))))
(assert= :boom (try (group-by (fn [x] (if (= x 50) (throw (ex-info "b" {})) x)) (range 100))
                    (catch Exception e :boom)))
(assert= {:a [{:a :a}]} (group-by :a [{:a :a}]))
(assert= {[1 2] 2} (frequencies [[1 2] '(1 2)]))
(defrecord WsiPair [a b])
(assert= 3 (count (frequencies (->WsiPair 1 1))))
;; a lazy input is consumed as it goes, not held whole
(assert= 1000 (count (frequencies (map #(mod % 1000) (range 2000000)))))
;; dense HAMT levels are array nodes: they grow, shrink and pack back
(let [ks (concat (range 3000) (map str (range 1000)) (map #(keyword (str "k" %)) (range 1000)))
      m (zipmap ks (range))
      gone (take-nth 3 ks)
      m2 (apply dissoc m gone)
      t2 (persistent! (reduce dissoc! (transient m) gone))]
  (assert= [5000 (- 5000 (count gone))] [(count m) (count m2)])
  (assert= (remove (set gone) ks) (keys m2))
  (assert= [true true] [(= m2 t2) (= (hash m2) (hash t2))])
  (assert= {} (apply dissoc m ks))
  (assert= {} (persistent! (reduce dissoc! (transient m) ks)))
  (assert= [2999 :gone] [(get m 2999) (get m2 2997 :gone)])
  (assert= #{} (apply disj (set ks) ks))
  (assert= (set (remove (set gone) ks)) (persistent! (reduce disj! (transient (set ks)) gone))))
;; a key queue (oldest out, newest in) keeps order and compacts its gaps
(let [m (reduce (fn [m i] (assoc (dissoc m i) (+ i 1000) i)) (zipmap (range 1000) (range 1000)) (range 9000))]
  (assert= (range 9000 10000) (keys m))
  (assert= true (= m (zipmap (range 9000 10000) (range 8000 9000)))))

;; syntax-quote resolves symbols as the JVM reader does: core names to
;; clojure.core, the rest to the current ns; specials, dotted and .method
;; names stay bare; x# is one gensym per syntax-quote
(defn sqj-local [] 1)
(assert= '(clojure.core/map user/sqj-local user/sqj-nope if let* recur .m java.lang.String :k)
         `(map sqj-local sqj-nope if let* recur .m java.lang.String :k))
(assert= [true false false] (let [[a b] `[x# x#]] [(= a b) (= a 'x#) (= `y# `y#)]))
(assert= 1 (user/sqj-local))
;; nested syntax-quote: the inner one becomes seq/concat code, ~~x reaches out
(assert= '(user/a 1 (clojure.core/seq (clojure.core/concat (clojure.core/list (quote user/b)) (clojure.core/list 1))))
         (let [x 1] `(a ~x `(b ~~x))))
(assert= [5 1] (let [x 1] (eval `(let [y# 5] `[~y# ~~x]))))
(assert= {:a 2 'user/b ['user/c 1 2]} `{:a ~(+ 1 1) b [c ~@[1 2]]})
(assert= [{:k 1} #{:s} ()] (let [x 1] (eval `[`{:k ~~x} `#{:s} `()])))
;; in a library: own defs, refers and aliases qualify; an ns-local name
;; shadowing a core special (meander's `and`) wins; nested macro calls
;; expand under the caller's ns, so its aliases resolve
(clove/eval-forms* "(ns sqj.lib) (defn helper [] :h) (defn and [& xs] :lib-and)
(defmacro call-helper [] `(helper))
(defmacro emit [] `[and when fresh x#])
(defmacro wrap [x] `(sqj.lib/unwrap ~x))
(defmacro unwrap [x] (if (= 'sqj.lib (ns-name *ns*)) :lib-ns :caller-ns))" "sqjtest")
(in-ns 'user)
(assert= :h (eval '(sqj.lib/call-helper)))
(let [[a w f g] (macroexpand-1 '(sqj.lib/emit))]
  (assert= '[sqj.lib/and clojure.core/when sqj.lib/fresh] [a w f])
  (assert= true (str/ends-with? (str g) "__auto__")))
(assert= :caller-ns (eval '(sqj.lib/wrap 1)))
;; macroexpand stops at let*/loop*/fn* instead of looping back to let
(assert= '(let* [x 1] x) (macroexpand '(let [x 1] x)))
(assert= '(loop* [i 0] i) (macroexpand '(loop [i 0] i)))
;; same-named multimethods in two namespaces keep separate tables
(clove/eval-forms* "(ns sqj.mm1) (defmulti op identity) (defmethod op :a [_] :one)
(ns sqj.mm2) (defmulti op (fn [x y] x)) (defmethod op :a [_ _] :two)" "sqjmm")
(in-ns 'user)
(assert= [:one :two] [(sqj.mm1/op :a) (sqj.mm2/op :a :b)])
;; satisfies? sees protocols extended to host interfaces
(defprotocol SqjP (sqjf [x]))
(extend-protocol SqjP clojure.lang.ISeq (sqjf [x] :seq))
(assert= [true false] [(satisfies? SqjP '(1)) (satisfies? SqjP 1)])
;; Class/forName of a class clove does not model is ClassNotFoundException
(assert= :cnf (try (Class/forName "no.such.Klass") (catch ClassNotFoundException _ :cnf)))
;; keys/vals take a vector of entries ((group-by f a-map) values)
(assert= ['(1 2) '(:a :b)] [(vals [[:a 1] [:b 2]]) (keys [[:a 1] [:b 2]])])
;; def, defn and defmacro return the var; defonce on a bound name is nil
(assert= "#'user/sqj-dv" (pr-str (def sqj-dv 1)))
(assert= "#'user/sqj-df" (pr-str (defn sqj-df [] 1)))
(assert= "#'user/sqj-dm" (pr-str (defmacro sqj-dm [] 1)))
(assert= nil (defonce sqj-dv 2))
(assert= "#'clojure.core/map" (pr-str (var map)))
;; priority-map: conj/into keep its indexes, it prints and compares as a map
(require (quote [clojure.data.priority-map :as pmq]))
(let [p (pmq/priority-map :a 3 :b 1 :c 2)]
  (assert= "{:b 1, :c 2, :a 3}" (pr-str p))
  (assert= "{:b 1, :c 2, :a 3}" (str p))
  (assert= [:d 0] (peek (conj p [:d 0])))
  (assert= [:e -1] (peek (into p {:e -1 :a 9})))
  (assert= "{:e -1, :b 1, :c 2, :a 9}" (pr-str (into p {:e -1 :a 9})))
  (assert= [:c 2] (peek (dissoc p :b)))
  (assert= [3 true false] [(p :a) (contains? p :b) (contains? p :z)])
  (assert= ['(:b :c :a) '(1 2 3)] [(keys p) (vals p)])
  (assert= [true true] [(= p {:a 3 :b 1 :c 2}) (= {:a 3 :b 1 :c 2} p)])
  (assert= "{}" (pr-str (empty p)))
  (assert= [:y 1] (peek (into (pmq/priority-map) [[:x 2] [:y 1]]))))

;; queues, deques and slices: FIFO order, and linear-time (a pop used to copy)
(let [q (into clojure.lang.PersistentQueue/EMPTY (range 1000))]
  (assert= (concat (range 500 1000) (range 1000 1500))
           (seq (reduce (fn [q i] (conj (pop q) i)) (into (nth (iterate pop q) 500) (range 1000 1500)) [])))
  (assert= (concat (range 1 1000) [:a :b]) (seq (into (pop q) [:a :b])))
  (assert= [1 nil] [(peek (into (pop q) (map inc) [5])) (peek (pop (conj clojure.lang.PersistentQueue/EMPTY 1)))])
  (assert= nil (seq (pop clojure.lang.PersistentQueue/EMPTY))))
(when-not (clove/env* "CLOVE_GC_STRESS")
 (let [n 100000 t (System/nanoTime)]
  (loop [q (into clojure.lang.PersistentQueue/EMPTY (range n))] (when (seq q) (recur (pop q))))
  (loop [v (subvec (vec (range n)) 1) i 0] (when (< i 50000) (recur (conj (subvec v 1) i) (inc i))))
  (loop [v (vec (range n))] (when (seq v) (recur (pop v))))
  (let [d (java.util.ArrayDeque.)]
    (dotimes [i 20000] (.push d i) (.add d i))
    (dotimes [_ 20000] (.poll d) (.pollLast d))
    (assert= 0 (.size d)))
  (assert= true (< (- (System/nanoTime) t) 60000000000))))   ; quadratic takes minutes
(assert= [[1 2 9] [1 2 3 4 5] [0 1 2 3]]
         (let [v [1 2 3 4 5] s (subvec v 0 2)] [(conj s 9) v (clove/vec-push-front* [1 2 3] 0)]))
(doseq [n [1 31 32 33 63 64 65 66 1056 1057 1088 1089 2000]]   ; pop across tail and root boundaries
  (let [v (vec (range n)) p (nth (iterate pop v) (quot n 2))]
    (assert= (range (- n (quot n 2))) p)
    (assert= (concat p (range 70)) (reduce conj p (range 70)))
    (assert= (concat p (range 70)) (into p (range 70)))
    (assert= (range n) v)))
(let [v (reduce clove/vec-push-front* [] (range 300))]   ; a GC inside push-front must not lose the backing tail
  (assert= (range 299 -1 -1) v)
  (assert= (concat (range 299 -1 -1) (range 40)) (reduce conj v (range 40))))
(let [d (java.util.ArrayDeque.)]
  (doseq [i (range 100)] (if (even? i) (.addFirst d i) (.addLast d i)))
  (assert= [98 99 100] [(.peekFirst d) (.peekLast d) (.size d)])
  (assert= [98 99 96 97] [(.pollFirst d) (.pollLast d) (.pop d) (.removeLast d)]))
;; java.util sets and sorted collections
(let [s (java.util.HashSet.)]
  (assert= [true false 2] [(.add s 1) (.add s 1) (some #(when-not (.add s %) %) [2 3 2])])
  (assert= [true false] [(contains? s 3) (contains? s 9)])
  (assert= [true false] [(.addAll s [3 4]) (.addAll s [3 4])]))
(assert= [true false] (let [l (java.util.ArrayList. [5 6])] [(.contains l 6) (.contains l 0)]))
(let [m (java.util.TreeMap. {1 :a 5 :b 9 :c})]
  (assert= [5 9 1 nil 1 9] [(.floorKey m 6) (.ceilingKey m 6) (.lowerKey m 5) (.higherKey m 9) (.firstKey m) (.lastKey m)])
  (assert= [5 :b] (.floorEntry m 6)))
(let [s (java.util.TreeSet. [3 1 2])]
  (assert= [1 3 2 2 2] [(.pollFirst s) (.pollLast s) (.first s) (.last s) (.floor s 7)]))
(let [q (java.util.PriorityQueue.)]
  (doseq [x [3 1 2 1]] (.add q x))
  (assert= [4 1 1 1 2 3 nil nil] [(.size q) (.peek q) (.poll q) (.poll q) (.poll q) (.poll q) (.poll q) (.peek q)]))
(let [q (java.util.PriorityQueue. 11 (fn [a b] (> (first a) (first b))))]
  (doseq [x [[1 :a] [3 :c] [2 :b]]] (.offer q x))
  (assert= [[3 :c] [2 :b] [1 :a]] [(.remove q) (.poll q) (.poll q)]))
;; arrays
(let [a (make-array Long/TYPE 2 3)]
  (aset a 1 2 7)
  (assert= [2 7 [[0 0 0] [0 0 7]]] [(alength a) (aget a 1 2) (mapv vec a)]))
(assert= [3 4] (let [a (to-array-2d [[1 2] [3 4]])] [(aget a 1 0) (aget a 1 1)]))
(assert= [[1 2 3] [0 9 9]] (let [a (int-array [3 1 2]) b (long-array 3)]
                             (java.util.Arrays/sort a) (java.util.Arrays/fill b 1 3 9) [(vec a) (vec b)]))
;; for / doseq :while after other modifiers
(assert= [0 2 4] (for [x (range) :when (even? x) :while (< x 6)] x))
(assert= [[0 0] [0 1] [0 2] [1 0] [1 1] [2 0]] (for [x (range 3) y (range 3) :let [z (+ x y)] :while (< z 3)] [x y]))
(assert= [0 1 2] (for [x (range) :while (< x 5) :let [y (* x x)] :while (< y 5)] x))
(assert= "0 2 4 " (with-out-str (doseq [x (range) :when (even? x) :while (< x 6)] (print x ""))))
;; digest bytes, BigInteger, format
(let [d (.digest (java.security.MessageDigest/getInstance "MD5") (.getBytes "abc"))]
  (assert= [true -112 16] [(bytes? d) (first d) (count d)])
  (assert= "900150983cd24fb0d6963f7d28e17f72" (apply str (map #(format "%02x" %) d)))
  (assert= "900150983cd24fb0d6963f7d28e17f72" (apply str (map #(format "%02x" (bit-and % 0xff)) d))))
(assert= ["4" "5" "0"] [(str (.modPow (biginteger 3) (biginteger 100) (biginteger 7))) (str (.modInverse (biginteger 3) (biginteger 7)))
                        (str (.modPow (biginteger 2) (biginteger 5) (biginteger 1)))])
(assert= ["152d02c7e14af67fffff" "99999999999999999999999"]
         [(format "%x" (biginteger 99999999999999999999999N)) (format "%d" (biginteger 99999999999999999999999N))])
(assert= "cba" (str (.reverse (StringBuilder. "abc"))))
(require '[clojure.java.io :as aoc-io])
(assert= ["x" "y"] (with-open [r (aoc-io/reader (char-array "x\ny"))] (doall (line-seq r))))
(assert= [[\a \b] [[1] nil]] [(vec (aclone (char-array "ab"))) (vec (aclone (object-array [[1] nil])))])
(assert= :fnf (try (require '[no.such.lib :as nsl]) (catch java.io.FileNotFoundException _ :fnf)))
;; get-in / comp / partial / juxt
(assert= [nil :d nil {:a 1} 2 :d] [(get-in {:a nil} [:a] :d) (get-in {} [:a :b] :d) (get-in {:a nil} [:a :b])
                                   (get-in {:a 1} nil) (get-in {:a [1 2]} '(:a 1)) (get-in {:a nil} [:a :b] :d)])
(assert= [6 7 [1 3] 10 [[3 2] [1] [0]]]
         [((comp inc inc +) 1 3) ((partial + 1 2) 4) ((juxt identity (partial + 2)) 1) ((partial + 1 2 3) 4)
          [((juxt + *) 1 2) ((juxt +) 1) ((juxt +))]])
(assert= {:a 1 :b 2} (merge {:a 1} [:b 2]))   ; JVM; babashka 1.13 throws

(println (str "tests complete: " @clove-test-passed " passed, " @clove-test-failed " failed"))
(when (pos? @clove-test-failed) (System/exit 1))
