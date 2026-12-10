#!/bin/sh
# ExecStop runs before the signal, not after it: the file it writes has to be
# complete while the service is still running, and the service's own SIGTERM
# handler appends after it.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'kill ${mgr:-0} 2>/dev/null || true; rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

cat > "$wrk/svc.sh" <<'SH'
#!/bin/sh
trap 'printf "term\n" >> "$1"; exit 0' TERM
while :; do sleep 0.05; done
SH
chmod +x "$wrk/svc.sh"

cat > "$wrk/slow.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh $wrk/svc.sh $wrk/order.out
ExecStop=/bin/sh -c "printf 'stop\n' >> $wrk/order.out"
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --control="$sock" --unit="$wrk/slow.service" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$sock" start slow >"$wrk/out" 2>&1 || fail "start failed"
"$ctl" --socket="$sock" status slow >"$wrk/st" 2>&1 || fail "status failed"
grep -q "started" "$wrk/st" || fail "the service did not start"
[ -f "$wrk/order.out" ] && fail "ExecStop ran before the stop request"

"$ctl" --socket="$sock" stop slow >"$wrk/out" 2>&1 || fail "stop failed"

i=0
while :; do
    "$ctl" --socket="$sock" status slow >"$wrk/st" 2>&1 || true
    grep -q "stopped" "$wrk/st" && break
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the service never stopped"
    sleep 0.05
done

[ -f "$wrk/order.out" ] || fail "ExecStop never ran"
got=$(cat "$wrk/order.out")
# sh's printf/cat both end the line; compare as text, not bytes.
[ "$got" = "$(printf 'stop\nterm')" ] ||
    fail "ExecStop and SIGTERM ran in the wrong order: $(printf '%s' "$got" | tr '\n' ' ')"

# A unit without ExecStop still stops: the signal path is unchanged.
cat > "$wrk/plain.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sleep 30
UNIT
"$ctl" --socket="$sock" load "$wrk/plain.service" >"$wrk/out" 2>&1 ||
    fail "load failed"
"$ctl" --socket="$sock" start plain >"$wrk/out" 2>&1 || fail "start plain failed"
"$ctl" --socket="$sock" stop plain >"$wrk/out" 2>&1 || fail "stop plain failed"

echo "ok"
