#!/usr/bin/env bash
# A short campaign for every fuzz target, cheap enough to run on every push.
#
# The on-demand workflow (.github/workflows/fuzz.yml) is where deep fuzzing
# happens: minutes per target, a corpus carried between runs, artifacts kept.
# This is the other half -- the part that makes a commit's own regressions
# visible in CI instead of at the next manual run. "Compiles" is not a claim
# about behaviour; 200 runs is not a campaign either.
#
# The budget is per target and in seconds, because libFuzzer's own clock is the
# only honest measure once the machine's speed is unknown: a run count that is
# one second on a fast runner is forty on a loaded one.
#
# The corpus is carried between pushes through the caller's cache. It grows by
# a few hundred inputs per campaign, and libFuzzer replays the whole directory
# before it starts exploring, so the set is capped: replaying is linear in file
# count and an uncapped corpus eventually spends the entire budget replaying
# itself. Newest files are kept, because they are the ones the last campaign
# found worth keeping.
set -euo pipefail

build=${1:?usage: fuzz-smoke.sh BUILD_DIR [SECONDS_PER_TARGET]}
budget=${2:-${FUZZ_SMOKE_SECONDS:-20}}
corpus=${FUZZ_SMOKE_CORPUS:-corpus-smoke}
artifacts=${FUZZ_SMOKE_ARTIFACTS:-artifacts}
cap=${FUZZ_SMOKE_CORPUS_CAP:-4000}
targets=${FUZZ_SMOKE_TARGETS:-"clock log-fields ini ctl"}

if ! [ -d "$build/tests/fuzz" ]; then
    echo "fuzz-smoke: $build has no fuzz targets; configure with -Dfuzz=true" >&2
    exit 2
fi

status=0
for target in $targets; do
    exe=$build/tests/fuzz/fuzz-$target
    if ! [ -x "$exe" ]; then
        echo "fuzz-smoke: $exe is missing" >&2
        status=1
        continue
    fi

    dir=$corpus/$target
    art=$artifacts/$target
    mkdir -p "$dir" "$art"

    n=$(ls -1 "$dir" 2>/dev/null | wc -l)
    if [ "$n" -gt "$cap" ]; then
        echo "fuzz-smoke: $target has $n inputs, keeping the newest $cap"
        ls -1t "$dir" | tail -n +"$((cap + 1))" |
            while IFS= read -r f; do rm -f "$dir/$f"; done
    fi

    args=("-max_total_time=$budget" "-timeout=10" "-rss_limit_mb=2048"
          "-print_final_stats=1" "-artifact_prefix=$art/")
    seeds=tests/fuzz/seeds/$target
    if [ -d "$seeds" ]; then
        args+=("$dir" "$seeds")
    else
        args+=("$dir")
    fi

    log=$art/run.log
    echo "--- $target (${budget}s, $(ls -1 "$dir" | wc -l) inputs before)"
    if "$exe" "${args[@]}" >"$log" 2>&1; then
        grep -E "^Done [0-9]+ runs|stat::(number_of_executed_units|peak_rss_mb)" \
            "$log" | tail -2
        echo "    corpus now $(ls -1 "$dir" | wc -l) inputs"
    else
        status=1
        echo "fuzz-smoke: $target FAILED" >&2
        tail -30 "$log" >&2
        # The input is worth more than the stack: without it the failure costs
        # another campaign to reproduce. Base64 in the log travels with the
        # workflow's own output, and the file itself goes up as an artifact.
        for crash in "$art"/crash-* "$art"/leak-* "$art"/timeout-* "$art"/oom-*; do
            [ -e "$crash" ] || continue
            echo "=== $crash" >&2
            base64 -w0 "$crash" >&2 || true
            echo >&2
        done
    fi
done

if [ "$status" -ne 0 ]; then
    echo "fuzz-smoke: at least one target failed; inputs are under $artifacts/" >&2
fi
exit "$status"
