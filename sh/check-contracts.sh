#!/usr/bin/env bash
# Check the documented public names and the llms.txt size without compiling the plugin or ingest.
set -euo pipefail
cd "$(dirname "$0")/.."
export LC_ALL=C
shopt -s nullglob globstar

# Agents load llms.txt whole, so it stays an index: link to the READMEs for detail.
budget=12288
size=$(wc -c <llms.txt)
if ((size > budget)); then
    echo "llms.txt: $size bytes is over the $budget byte budget; move detail to the READMEs and link to it" >&2
    exit 1
fi

# Read production sources before the two documents. GNU awk comes with the Nix
# lint shell. Keep the extractors next to the Markdown conventions they check.
gawk -f - ingest/src/**/*.rs plugin/src/*.{cpp,h,mm} js/src/*.ts llms.txt docs/troubleshooting.md <<'AWK'
function error(message) {
    print FILENAME ":" FNR ": " message > "/dev/stderr"
    failed = 1
}
function define(kind, name) {
    defined[kind][name] = FILENAME
}
function mention(kind, name) {
    if (!(name in defined[kind]))
        error("unknown " kind " `" name "`")
    if (FILENAME == "llms.txt")
        documented[kind][name] = 1
}

# usage_rs derives kebab-case long names from Rust field names.
function cli(code,    attr, field, m) {
    while (match(code, /#\[usage\(([^]]*)\)\][[:space:]]*([a-z0-9_]+)[[:space:]]*:/, m)) {
        code = substr(code, RSTART + RLENGTH)
        attr = m[1]
        field = m[2]
        if (match(attr, /\<long[[:space:]]*=[[:space:]]*"([^"]+)"/, m))
            define("ingest", "--" m[1])
        else if (attr ~ /\<long\>/)
            define("ingest", "--" gensub(/_/, "-", "g", field))
        if (match(attr, /"(MOQ_INGEST_[A-Z0-9_]+)"/, m))
            define("ingest", m[1])
    }
}
function routes(code,    m) {
    while (match(code, /\.route[[:space:]]*\([[:space:]]*"([^"]+)"/, m)) {
        define("ingest", m[1])
        code = substr(code, RSTART + RLENGTH)
    }
}
function plugin(code, kind,    m) {
    if (!match(code, /\.id[[:space:]]*=[[:space:]]*"([^"]+)"/, m))
        error("missing OBS registration")
    else
        define("OBS ID", m[1])
    if (kind == "encoder") return

    # Exclude encoder overrides (video_settings), info labels and buttons.
    gsub(/[[:space:]]+/, " ", code)
    while (match(code, /((MoQString|obs_data_\w+)\( *settings|obs_properties_add_\w+\( *\w+), *"([^"]+)"[^;]*;/, m)) {
        code = substr(code, RSTART + RLENGTH)
        if (m[0] ~ /obs_properties_add_button|OBS_TEXT_INFO/) continue
        define(kind, m[3])
    }
}

BEGINFILE { code = ""; section = ""; skip = FILENAME ~ /\/test\.rs$|\.test[.-]/ }
FILENAME ~ /\/src\// {
    if (/^mod tests? \{/) skip = 1
    if (!skip && !/^[[:space:]]*(\/\/|\*)/) code = code $0 "\n"
    next
}
ENDFILE {
    if (FILENAME == "ingest/src/main.rs") cli(code)
    if (FILENAME ~ /^ingest\/src\/(admin|multitrack)\.rs$/) routes(code)
    if (FILENAME == "plugin/src/moq-service.cpp") plugin(code, "service")
    if (FILENAME == "plugin/src/moq-source.cpp") plugin(code, "source")
    if (FILENAME == "plugin/src/moq-audio-encoder.cpp") plugin(code, "encoder")
    split(FILENAME, path, "/")
    src[path[1]] = src[path[1]] code
}

/^## / { section = $0 }
{
    # The quickstart invokes moq, flatpak has its own --env, and --config-url
    # belongs to OBS. Match complete names (including nested route segments).
    line = $0
    if (/^moq / || /^flatpak run /) line = ""
    sub(/With `--config-url`/, "", line)
    n = patsplit(line, names, /(^|[` /])--[[:alnum:]][[:alnum:]_-]*|MOQ_INGEST_\w+|\/v1\/[[:alnum:]_{}\/.-]+/)
    for (i = 1; i <= n; i++) mention("ingest", gensub(/^[` /]--/, "--", 1, names[i]))

    n = patsplit(line, ids, /\<moq_[a-z0-9_]+\>/)
    for (i = 1; i <= n; i++) mention("OBS ID", ids[i])

    # Check each OBS settings object independently, including shared keys.
    kind = /`inputSettings`/ ? "source" : /`streamServiceSettings`|debug keys on the stream service/ ? "service" : ""
    n = split(line, spans, "`")
    for (i = 2; i <= n; i += 2) {
        if (match(spans[i], /^(GET|POST|PUT|PATCH|DELETE) (\/[^ ]+)$/, route) && route[2] !~ /^\/v1\//)
            mention("ingest", route[2])
        key = spans[i]
        sub(/: .*/, "", key)
        if (key !~ /^[a-z][a-z_0-9]*$/ || key == "false" || key == "true") continue
        if (key ~ /^(insecure_tls|quic_keylog)$/ && /Legacy/ &&
            index(src["plugin"], "obs_data_erase(settings, \"" key "\"")) continue
        if (kind) mention(kind, key)
        else if (section ~ /^## Plugin over/ || /MoQ service|MoQ Source|plugin setting/ ||
                 (section !~ /moq-ingest/ && key ~ /_/ && key !~ /^(browser_source|reroute_audio)$/)) {
            if (!(key in defined["service"] || key in defined["source"] || key in defined["OBS ID"]))
                error("unknown plugin setting `" key "`")
        }
    }
}

# Adapt the few formatted messages to their displayed forms. Check literal
# substrings, never interpret Markdown text as a regular expression.
function messages(    m, kind, n, i, j, k, fns, names) {
    if (match(src["js"], /const PROBE = "([^"]+)"/, m))
        gsub(/[$]\{PROBE\}/, m[1], src["js"])
    if (match(src["js"], /const START_TIMEOUT = Duration\.secs\(([0-9]+)\)/, m))
        gsub(/[$]\{START_TIMEOUT\.asSecs\(\)\}/, m[1], src["js"])
    if (match(src["js"], /[$]\{browser \? "([^"]+)" : "([^"]+)"\}/, m))
        src["js"] = gensub(/[$]\{browser [^}]+\}/, m[1], "g", src["js"]) "\n" gensub(/[$]\{browser [^}]+\}/, m[2], "g", src["js"])

    # Expand ${field} only with the names its own function accepts.
    n = split(src["js"], fns, /\nfunction /)
    for (i = 1; i <= n; i++) {
        if (!match(fns[i], /\<field: ("[^"]+"( \| "[^"]+")*)/, m)) continue
        k = split(m[1], names, "\"")
        for (j = 2; j <= k; j += 2)
            src["js"] = src["js"] "\n" gensub(/[$]\{field\}/, names[j], "g", fns[i])
    }

    gsub(/\\"/, "\"", src["ingest"])
    gsub(/\{field\}/, "...", src["ingest"])
    gsub(/\{\{stream_key\}\}/, "{stream_key}", src["ingest"])
    gsub(/\{index\}/, "j", src["ingest"])
    gsub(/\{earlier\}/, "i", src["ingest"])

    if (match(src["plugin"], /QString summary = "● ([^"]+)"/, m))
        gsub(/summary \+= "/, m[1], src["plugin"])
    if (match(src["plugin"], /"%s( track error:[^"]*)"/, m)) {
        for (kind in tracks)
            if (index(src["plugin"], "make_shared<Track>(\"" kind "\""))
                src["plugin"] = src["plugin"] "\n" kind m[1]
    }
    if (match(src["plugin"], /codec \+ "([^"]+)" \+ error\.to_string\(\)/, m))
        gsub(/" \+ conn->video_error/, "<codec>" m[1] "<error>", src["plugin"])
    gsub(/" \+ (conn->(audio|catalog)_error|error\.to_string\(\))/, "<error>", src["plugin"])
}
BEGIN {
    tracks["Video"] = tracks["Audio"] = 1
    upstream["Unauthorized"] = upstream["Forbidden"] = upstream["authorization token expired"] = 1
    # OBS module loader and upstream moq CLI transport diagnostics.
    upstream["compiled with newer libobs 33.0"] = upstream["Module '…' not loaded"] = 1
    upstream["Skipping module '…', is disabled"] = upstream["… not on safe list"] = 1
    upstream["transport=webtransport"] = upstream["transport=websocket"] = 1
    upstream["using WebSocket fallback"] = upstream["QUIC reachable again; leaving the WebSocket fallback"] = 1
}
FILENAME == "docs/troubleshooting.md" && FNR == 1 { messages() }
FILENAME == "docs/troubleshooting.md" && /^\|/ {
    # Only the first column after the symptom index contains lookup keys.
    if (!section) next
    component = section ~ /moq-ingest/ ? "ingest" : section ~ /web page/ ? "js" : "plugin"
    split($0, cells, "|")
    n = split(cells[2], spans, "`")
    for (i = 2; i <= n; i += 2)
        if (!(spans[i] in upstream) && !index(src[component], spans[i]))
            error("no " component " message matching `" spans[i] "`")
}
END {
    for (kind in defined)
        for (name in defined[kind])
            if (!(name in documented[kind])) {
                print "llms.txt: missing " kind " `" name "` from " defined[kind][name] > "/dev/stderr"
                failed = 1
            }
    exit failed
}
AWK

# Follow both ./ and owner/repo/...@ref calls to self-hosted workflows.
# Only a path listed in its own High bullet counts, not a prose reference.
gawk -f - RISK.md .github/workflows/*.{yml,yaml} <<'AWK'
FILENAME == "RISK.md" {
    if (/^## /) high = $0 == "## High"
    if (high && match($0, /^- `([^`]+)`/, m)) listed[m[1]] = 1
    next
}
{
    sub(/(^|[[:space:]])#.*/, "")
    gsub(/["']/, "")
    yaml = yaml " " $0
}
ENDFILE {
    gsub(/[[:space:]]+/, " ", yaml)
    # A custom label or group can select a self-hosted runner without ever
    # saying "self-hosted". Require review unless the runner is a literal
    # GitHub-hosted image. This conservatively includes dynamic matrices.
    gsub(/\<runs-on *: *(ubuntu|macos|windows)-(latest|[0-9]+(\.[0-9]+)?)(-arm|-intel)?([ ,}]|$)/, " ", yaml)
    # A caller can also pass the label as a reusable workflow input.
    if (tolower(yaml) ~ /self-hosted/ || yaml ~ /\<runs-on *:/) hosted[FILENAME] = 1
    if (yaml ~ /\<(id-token|packages|contents) *: *(>[-+]? )?write\>|permissions *: *write-all\>/)
        privileged[FILENAME] = 1
    while (match(yaml, /\<uses *: *(>[-+]? )?(moq-dev\/obs|\.)\/(\.github\/workflows\/[^@ ,}]+\.ya?ml)/, m)) {
        yaml = substr(yaml, RSTART + RLENGTH)
        callers[m[3]][FILENAME] = 1
    }
    yaml = ""
}
function require_high(file,    caller) {
    if (file in required) return
    required[file] = 1
    for (caller in callers[file]) require_high(caller)
}
END {
    for (file in hosted) require_high(file)
    for (file in privileged) required[file] = 1
    for (file in required)
        if (!(file in listed)) {
            print "RISK.md: list `" file "` under ## High (write access or possible self-hosted runner)" > "/dev/stderr"
            failed = 1
        }
    exit failed
}
AWK
