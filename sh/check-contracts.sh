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
# Paths are relative so the fixtures below can run it on a temporary tree.
check_docs() {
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
    # Match complete names (including nested route segments).
    n = patsplit($0, names, /MOQ_INGEST_\w+|\/v1\/[[:alnum:]_{}\/.-]+/)
    for (i = 1; i <= n; i++) mention("ingest", names[i])

    # Other sections document flags of moq, OBS, and other programs. In this
    # one, --config-url belongs to OBS.
    if (section ~ /moq-ingest/) {
        line = $0
        sub(/With `--config-url`/, "", line)
        n = patsplit(line, names, /(^|[` /])--[[:alnum:]][[:alnum:]_-]*/)
        for (i = 1; i <= n; i++) mention("ingest", gensub(/^[` /]--/, "--", 1, names[i]))
    }

    n = patsplit($0, ids, /\<moq_[a-z0-9_]+\>/)
    for (i = 1; i <= n; i++) mention("OBS ID", ids[i])

    # Check each OBS settings object independently, including shared keys.
    kind = /`inputSettings`/ ? "source" : /`streamServiceSettings`|debug keys on the stream service/ ? "service" : ""
    n = split($0, spans, "`")
    for (i = 2; i <= n; i += 2) {
        if (match(spans[i], /^(GET|POST|PUT|PATCH|DELETE) (\/[^ ]+)$/, route) && route[2] !~ /^\/v1\//)
            mention("ingest", route[2])
        key = spans[i]
        sub(/: .*/, "", key)
        if (key !~ /^[a-z][a-z_0-9]*$/ || key == "false" || key == "true") continue
        if (key ~ /^(insecure_tls|quic_keylog)$/ && /Legacy/ &&
            index(src["plugin"], "obs_data_erase(settings, \"" key "\"")) continue
        if (kind) mention(kind, key)
        else if (section ~ /^## Plugin over/ || /MoQ service|MoQ Source|plugin setting/) {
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
}

# Prove what the checker accepts and rejects on a minimal tree, so a loosened
# pattern fails here instead of silently passing stale documentation.
fixtures=$(mktemp -d)
trap 'rm -rf "$fixtures"' EXIT
mkdir -p "$fixtures"/{ingest/src,plugin/src,js/src,docs}
cat >"$fixtures/ingest/src/main.rs" <<'RUST'
#[usage(long, env = "MOQ_INGEST_RTMP_BIND")]
rtmp_bind: String,
RUST
echo '.route("/v1/streams", get(streams))' >"$fixtures/ingest/src/admin.rs"
cat >"$fixtures/plugin/src/moq-service.cpp" <<'CPP'
info.id = "moq_service";
obs_data_get_string(settings, "server");
CPP
cat >"$fixtures/plugin/src/moq-source.cpp" <<'CPP'
info.id = "moq_source";
obs_data_get_bool(settings, "pause_when_hidden");
CPP
echo 'info.id = "moq_opus";' >"$fixtures/plugin/src/moq-audio-encoder.cpp"

# expect <error, or empty to pass> <troubleshooting text> [<llms.txt name to omit>]
expect() {
    local want=$1 doc=$2 omit=${3:-} got status=0
    sed "s|\`$omit\`||" >"$fixtures/llms.txt" <<'MD'
## Plugin over obs-websocket
`moq_service` `moq_source` `moq_opus`
`streamServiceSettings` key `server`
`inputSettings` key `pause_when_hidden`
## `moq-ingest`
`--rtmp-bind` `MOQ_INGEST_RTMP_BIND` `GET /v1/streams`
MD
    printf '%s\n' "$doc" >"$fixtures/docs/troubleshooting.md"
    got=$(cd "$fixtures" && check_docs 2>&1) || status=$?
    # Exactly one error, or none: an unrelated failure must not satisfy a case.
    if [[ -z $want && $status == 0 && -z $got ]]; then return; fi
    if [[ -n $want && $status == 1 && $got == *": $want"* && $got != *$'\n'* ]]; then return; fi
    printf 'check-contracts fixture: expected %s for:\n%s\ngot (exit %s): %s\n' "${want:-no error}" "$doc" "$status" "$got" >&2
    exit 1
}

# Names of other programs pass outside the sections that own ours.
expect '' $'## OBS crashes on quit\nStart without `--minimize-to-tray`. The stack shows `copy_audio_data`.'
expect '' $'## Logs\nmoq --connect URL\nflatpak run --env=RUST_LOG=debug com.obsproject.Studio'
expect '' $'## `moq-ingest` problems\nmoq-ingest --rtmp-bind ADDR\nWith `--config-url`, OBS downloads it.'

# Flags are ours in moq-ingest sections. Variables and routes are ours anywhere.
expect 'unknown ingest `--bogus`' $'## `moq-ingest` problems\n### Rejected\nmoq-ingest --bogus'
expect 'unknown ingest `--minimize-to-tray`' $'## `moq-ingest` problems\nPass `--minimize-to-tray`.'
expect 'unknown ingest `MOQ_INGEST_BOGUS`' $'## Logs\nSet `MOQ_INGEST_BOGUS`.'
expect 'unknown ingest `/v1/bogus`' $'## Logs\nCall `GET /v1/bogus`.'

# Each plugin-setting context still rejects unknown names.
expect 'unknown plugin setting `bogus_key`' $'## Plugin over obs-websocket\nSet `bogus_key`.'
expect 'unknown source `server`' $'## Setup\n`inputSettings` key `server`.'
expect 'unknown service `pause_when_hidden`' $'## Setup\n`streamServiceSettings` key `pause_when_hidden`.'
for context in 'MoQ service' 'MoQ Source' 'plugin setting'; do
    expect 'unknown plugin setting `bogus_key`' $'## Setup\n'"Set the $context \`bogus_key\`."
done
expect 'unknown OBS ID `moq_bogus`' $'## Setup\nAdd `moq_bogus`.'

# llms.txt must document every public name.
expect 'missing ingest `--rtmp-bind` from ingest/src/main.rs' '' --rtmp-bind
expect 'missing ingest `MOQ_INGEST_RTMP_BIND` from ingest/src/main.rs' '' MOQ_INGEST_RTMP_BIND
expect 'missing service `server` from plugin/src/moq-service.cpp' '' server
expect 'missing source `pause_when_hidden` from plugin/src/moq-source.cpp' '' pause_when_hidden

check_docs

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
