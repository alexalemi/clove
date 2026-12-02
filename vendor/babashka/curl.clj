(ns babashka.curl
  "babashka.curl API over the curl program.
   Options: :headers :query-params :form-params :body (string or file) :basic-auth
   :raw-args :throw :follow-redirects :as (:bytes or a string by default)."
  (:refer-clojure :exclude [get])
  (:require [clojure.string :as str]
            [clojure.java.shell :as shell]))

(defn- encode [x]
  (apply str (map (fn [b]
                    (let [b (bit-and b 0xff) c (char b)]
                      (if (and (< b 128) (re-matches #"[A-Za-z0-9._~-]" (str c))) c (format "%%%02X" b))))
                  (.getBytes (if (keyword? x) (name x) (str x))))))

(defn- params [m]
  (str/join "&" (map (fn [[k v]] (str (encode k) "=" (encode v))) m)))

(defn- quoted [s]
  (str "\"" (reduce (fn [s [a b]] (str/replace s a b)) (str s)
                    [["\\" "\\\\"] ["\"" "\\\""] ["\n" "\\n"] ["\r" "\\r"] ["\t" "\\t"]])
       "\""))

(defn- header-line [k v]
  (let [l (str (if (keyword? k) (name k) k) ": " v)]
    (when (re-find #"[\r\n]" l) (throw (IllegalArgumentException. "babashka.curl: newline in a header")))
    l))

;; Everything goes to curl as a config on stdin: argv is visible in `ps`, and
;; headers often hold a session cookie.
(defn- config [{:keys [method url headers query-params form-params body basic-auth follow-redirects compressed]} head]
  (let [url (if (seq query-params)
              (str url (if (str/includes? url "?") "&" "?") (params query-params))
              url)
        file? (and body (not (string? body)))]
    (str/join "\n"
      (remove nil?
        (concat
          ["silent" "show-error" "globoff"
           (when-not (false? compressed) "compressed")
           (when-not (false? follow-redirects) "location")
           (if (= method :head) "head" (str "request = " (quoted (str/upper-case (name method)))))
           (str "dump-header = " (quoted head))
           (when (= method :head) "output = \"/dev/null\"")
           (when basic-auth
             (str "user = " (quoted (if (string? basic-auth) basic-auth (str/join ":" basic-auth)))))]
          (map (fn [[k v]] (str "header = " (quoted (header-line k v)))) headers)
          [(when form-params (str "data-raw = " (quoted (params form-params))))
           (when body (if file?
                        (str "data-binary = " (quoted (str "@" body)))
                        (str "data-raw = " (quoted body))))
           (str "url = " (quoted url))])))))

;; With redirects the dump holds one head per response; the last is the answer.
(defn- parse-head [s]
  (let [[status & lines] (str/split-lines (last (re-seq #"(?s)HTTP/.*?(?=\r?\n\r?\n|$)" s)))]
    {:status (parse-long (second (str/split status #"\s+")))
     :headers (reduce (fn [m l]
                        (let [[k v] (str/split l #":\s*" 2) k (str/lower-case k)]
                          (assoc m k (if-let [old (m k)]
                                       (if (vector? old) (conj old v) [old v])
                                       v))))
                      {} (filter #(str/includes? % ":") lines))}))

(def ^:private ok-status? (into #{300 301 302 303 304 307} (range 200 208)))

(defn request [{:keys [as raw-args] :as opts}]
  (when-not (contains? #{nil :bytes} as)
    (throw (IllegalArgumentException. (str "babashka.curl: :as " as " is not supported"))))
  (let [head (str (java.io.File/createTempFile "clove-curl" ".head"))]
    (try
      ;; -q must come first: it keeps ~/.curlrc out, as a stray --include would end up in the body
      (let [{:keys [exit out err]} (apply shell/sh (concat ["curl" "-q" "-K" "-"] (map str raw-args)
                                                           [:in (config (merge {:method :get} opts) head)]))
            h (slurp head)
            r (merge (when (str/starts-with? h "HTTP/") (parse-head h))
                     {:body (if (= as :bytes) (.getBytes out) out) :err err :exit exit})]
        (cond
          (false? (:throw opts)) r
          (not (zero? exit)) (throw (ex-info (str "babashka.curl: " (str/trim err)) r))
          (not (ok-status? (:status r))) (throw (ex-info (str "babashka.curl: status " (:status r)) r))
          :else r))
      (finally (clove/file-op* :delete head)))))

(defn- req [method url opts] (request (assoc opts :method method :url url)))
(defn get    ([url] (get url {}))    ([url opts] (req :get url opts)))
(defn head   ([url] (head url {}))   ([url opts] (req :head url opts)))
(defn post   ([url] (post url {}))   ([url opts] (req :post url opts)))
(defn put    ([url] (put url {}))    ([url opts] (req :put url opts)))
(defn patch  ([url] (patch url {}))  ([url opts] (req :patch url opts)))
(defn delete ([url] (delete url {})) ([url opts] (req :delete url opts)))
