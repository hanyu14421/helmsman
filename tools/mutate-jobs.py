#!/usr/bin/env python3
"""Break `list-jobs`, and check that the suite says so by name.

A job here is a row in the wait table: a request the manager still owes an
answer. Three things make that row worth printing, and each one has a judge:

  - it has a number of its own, so two snapshots can be compared and a future
    `cancel` has something to name; without one, `list-jobs` prints nothing at
    all and looks like an idle machine
  - `queued` is read from the unit (has it tried yet?), not assumed from how
    the hold began; a row that says `running` about a start nobody attempted
    sends the reader to the wrong file
  - an empty table says `no jobs`, not `none`: an idle manager is not an empty
    disk, and the two answers are read at different times
  - `cancel` takes the park away, not just the answer: a stopped park that is
    only *answered* is the same start running one second later, and a park
    answered for one of its waiters abandons the rest of them

  survived   the suite stayed green, so the rule is not pinned.
  broke      the mutation did not compile, or its source text is gone; fix the
             mutation, not the test.

Sources are restored in a `finally` and the unmutated judges are run at the
end, so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-jobs.py [--build DIR] [--only NAME] [--list]
"""

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mutation_judge as mj  # noqa: E402  (tools/ is not a package)

# (name, path, original text, mutated text, judge). Each original must occur
# exactly once: a refactor that moves the code makes this script fail loudly
# instead of quietly mutating nothing.
MUTATIONS = [
    (
        # A job with no number: every row is 0, the ascending scan skips them
        # all, and `list-jobs` answers `no jobs` while a start is parked.
        "job-number-never-handed-out",
        "src/control/waits.c",
        "        ctl->jobs[i].id = ++ctl->next_job;",
        "        ctl->jobs[i].id = 0;",
        "stop-restart.sh",
    ),
    (
        # The phase guessed from the hold instead of read from the unit: a
        # start parked behind a stop is printed as `running`, which is the
        # claim that an attempt exists when none does.
        "queued-phase-read-as-running",
        "src/control/waits.c",
        "        if (hs_ctl_job_queued(ctl, j) && svc && svc->park.used) {",
        "        if (false) {",
        "stop-restart.sh",
    ),
    (
        # The flip read one generation too late: a start the machine has
        # already accepted still prints `queued`, so a mount(2) in flight and a
        # request nobody has looked at read the same.
        "queued-off-by-one-at-the-flip",
        "src/control/waits.c",
        "    return svc->begun_gen < j->gen;",
        "    return svc->begun_gen <= j->gen;",
        "mount-async.sh",
    ),
    (
        # The flip point writes nothing: `begun_gen` stays where it was, so a
        # start the machine is already doing still reads `queued` -- the row
        # claims nobody has looked at a mount(2) that is in flight.
        "begun-gen-never-bumps",
        "src/service/supervise.c",
        "    svc->begun_gen = svc->intent_gen;",
        "    svc->begun_gen = 0;",
        "mount-async.sh",
    ),
    (
        # The empty answer borrows `list`'s word: `no jobs` and `none` are the
        # same three letters to a reader skimming, and they are different facts.
        "empty-job-table-says-none",
        "src/control/list.c",
        '        return rows == 0 ? "no jobs" : "jobs listed";',
        '        return rows == 0 ? "none" : "jobs listed";',
        "unit:test-control:list-jobs",
    ),
    (
        # Cancelling a parked start answers the client and leaves the park
        # standing: the stop finishes and the start nobody wants any more runs
        # anyway. The client is told it was cancelled, so only the unit's state
        # afterwards says otherwise.
        "cancel-leaves-the-park",
        "src/control/waits.c",
        """        (void)snprintf(unit, sizeof(unit), "%s", j->unit);
        (void)hs_supervisor_stop(svc->sup, svc);""",
        """        (void)snprintf(unit, sizeof(unit), "%s", j->unit);
        (void)0;""",
        "stop-restart.sh",
    ),
    (
        # Cancel answers the waiter it was told about and leaves the others on
        # the same park: they are waiting for a start that will never come, and
        # nothing in the manager will ever speak to them again.
        "cancel-answers-one-waiter",
        "src/control/waits.c",
        """            if (!o->used || o->want != HS_JOB_START ||
                !hs_ctl_job_queued(ctl, o) || strcmp(o->unit, unit) != 0)""",
        """            if (!o->used || o->want != HS_JOB_START ||
                !hs_ctl_job_queued(ctl, o) || o->id != job)""",
        "stop-restart.sh",
    ),
    (
        # A cancel that stops the unit but forgets to say so: the client gets
        # the mount's own verdict -- `enoent`, the same answer it would have got
        # without asking for anything -- and `cancel` becomes a slow way of
        # writing `stop`.
        "cancel-forgets-the-mark",
        "src/control/waits.c",
        """    j->cancelled = true;
    (void)hs_supervisor_stop(svc->sup, svc);""",
        """    (void)0;
    (void)hs_supervisor_stop(svc->sup, svc);""",
        "mount-async.sh",
    ),
    (
        # The stop that ended the attempt is not named: the mount is refused,
        # nothing is mounted, the stop is satisfied by the refusal, the unit is
        # not failed -- so the start reads as `ok` to the client that asked for
        # it, and to the activation line that took its word from the same
        # function. One branch, two readers, both lied to.
        "attempted-start-reads-as-ok",
        "src/service/outcome.c",
        """    if (svc->rt.state == HS_SVC_STOPPED && svc->stop_requested &&
        !hs_state_is_failed(&svc->rt)) {""",
        """    if (false) {""",
        "mount-async.sh",
    ),
    (
        # The early return for a RunStop= that is already running comes before
        # the park is withdrawn: the client is told its request was cancelled,
        # the cleanup finishes, and `after_stop()` runs the start nobody wants
        # any more. A stop that starts the unit.
        "park-survives-a-join",
        "src/service/supervise.c",
        """    (void)hs_service_unpark(svc);
    svc->waiting_deps = false;""",
        """    if (svc->stop_pid > 0)
        return 0;
    (void)hs_service_unpark(svc);
    svc->waiting_deps = false;""",
        "stop-restart.sh",
    ),
    (
        # The park is the unit's, but the row names the request: two clients
        # waiting on one stop print two numbers, and the row stops being a
        # pointer to the thing being waited on.
        "park-number-per-request",
        "src/control/waits.c",
        """                         j->id, job_verb(j->verb), j->unit, svc->park.id,""",
        """                         j->id, job_verb(j->verb), j->unit, j->id,""",
        "stop-restart.sh",
    ),
    (
        # A job that dies with its client: the manager has nothing left to say
        # about an operation it is still running, and `list-jobs` shows an idle
        # machine while a mount(2) sits in a helper child.
        "detach-frees-the-job",
        "src/control/waits.c",
        """        j->listener = NULL;
        hs_log(HS_LOG_INFO, "job %lu %s %s: the client left, the job goes on",""",
        """        j->used = false;
        j->listener = NULL;
        hs_log(HS_LOG_INFO, "job %lu %s %s: the client left, the job goes on",""",
        "mount-async.sh",
    ),
    (
        # The outcome line is what a job has instead of a reply when nobody is
        # listening; without it the only trace is the unit's own state.
        "outcome-line-left-out",
        "src/service/outcome.c",
        """    if (o->kind == HS_OUTCOME_JOB) {
        if (o->ok)
            hs_log(HS_LOG_NOTICE, "job %lu %s %s result=ok age=%lums", o->job,
                   o->verb, o->unit, o->age_ms);
        else
            hs_log(HS_LOG_NOTICE,
                   "job %lu %s %s result=failed reason=\\"%s\\" age=%lums",
                   o->job, o->verb, o->unit, o->why, o->age_ms);
    } else {""",
        """    if (o->kind == HS_OUTCOME_JOB) {
        /* filed, not said: the view keeps it, the log never had it */
    } else {""",
        "mount-async.sh",
    ),
    (
        # A row that does not say nobody is listening: the operator cannot tell
        # a job with a client from one whose answer is going nowhere.
        "unattended-left-unsaid",
        "src/control/waits.c",
        """                         "JOB id=%lu verb=%s unit=%s phase=running "
                         "age=%lums%s\\n",
                         j->id, job_verb(j->verb), j->unit, age,
                         j->listener ? "" : " unattended");""",
        """                         "JOB id=%lu verb=%s unit=%s phase=running "
                         "age=%lums\\n",
                         j->id, job_verb(j->verb), j->unit, age);""",
        "mount-async.sh",
    ),
    (
        # The row names the doing instead of the asking: a restart in its start
        # half is listed as a start, so the operator chases a request that was
        # never made and loses the one that was.
        "restart-says-start",
        "src/control/commands.c",
        "                job->want = HS_JOB_START;",
        "                job->want = HS_JOB_START;\n                job->verb = HS_JOB_START;",
        "mount-async.sh",
    ),
    (
        # A cancel that needs a client: the job is refused only if somebody is
        # still reading, so an orphan runs to completion because its listener
        # went home. The number is the handle; nothing else is.
        "cancel-needs-a-listener",
        "src/control/waits.c",
        """    if (j->verb == HS_JOB_STOP) {""",
        """    if (j->verb == HS_JOB_STOP || !j->listener) {""",
        "mount-async.sh",
    ),
    (
        # The refusal with an operation behind it: the client is told there was
        # no room, and the mount runs anyway -- the exact shape of taking the
        # slot after acting instead of before.
        "refusal-leaves-the-start-running",
        "src/control/commands.c",
        """        job = hs_ctl_job_open(ctl, c, req.id, req.arg, HS_JOB_START,
                              held && held->park.used);
        if (!job) {""",
        """        job = hs_ctl_job_open(ctl, c, req.id, req.arg, HS_JOB_START,
                              held && held->park.used);
        if (!job) {
            (void)hs_ctl_do_start(ctl, req.arg, payload, sizeof(payload));""",
        "job-capacity.sh",
    ),
    (
        # The command and the settle sink both answer, and the client gets the
        # one that lacks what only the command knew: the ring it was refused by.
        "settle-answers-what-the-command-holds",
        "src/control/waits.c",
        """        if (!j->used || !j->handed || j->want != HS_JOB_START ||
            strcmp(j->unit, svc->name) != 0)""",
        """        if (!j->used || j->want != HS_JOB_START ||
            strcmp(j->unit, svc->name) != 0)""",
        "semantics.sh",
    ),
    (
        # The line never written: every activation is silent, and the machine's
        # own starts are back to being inferred from the state words around
        # them -- the gap this file exists to close.
        "activation-line-left-out",
        "src/service/outcome.c",
        """    if (!svc || svc->act == HS_ACT_NONE)
        return;""",
        """    return;""",
        "activation.sh",
    ),
    (
        # Every cause reads the same: a requirement pulled up for someone
        # else's start is reported as if the boot loop had asked for it, which
        # is a true-looking line pointing at the wrong reason.
        "activation-cause-lost",
        "src/service/outcome.c",
        """    case HS_ACT_GATE:
        return "gate";""",
        """    case HS_ACT_GATE:
        return "boot";""",
        "activation.sh",
    ),
    (
        # The gate starts a requirement the way a client would: an activation
        # with nobody's name on it, and no line, because no mark was set.
        "gate-start-forgets-the-cause",
        "src/service/gate.c",
        """        int rc = hs_supervisor_activate(sup, dep, HS_ACT_GATE);""",
        """        int rc = hs_supervisor_start_with_deps(sup, dep);""",
        "activation.sh",
    ),
    (
        # A request still on its way is reported as an outcome: the unit is
        # stopped because it is waiting, and the line calls that a failure.
        "activation-reports-a-wait",
        "src/service/outcome.c",
        """        if (svc->park.used || svc->waiting_deps || svc->waiting_conflicts)
            return;""",
        """        if (false)
            return;""",
        "activation.sh",
    ),
    (
        # A one-shot that ran and exited is counted as a failed start, because
        # the unit is not up any more: `started` never printed for it, and the
        # state alone cannot tell "gone" from "never began".
        "oneshot-read-as-a-failure",
        "src/service/outcome.c",
        """            ok = hs_service_outcome(svc, why, sizeof(why));""",
        """            ok = hs_service_outcome(svc, why, sizeof(why)) && false;""",
        "activation.sh",
    ),
    (
        # A finish said but not filed: the log has the sentence and the view
        # does not, which is the whole defect `list-done` was added to remove.
        "finish-filed-nowhere",
        "src/service/outcome.c",
        """    sup->done[sup->done_head] = *o;
    sup->done_head = (sup->done_head + 1) % HS_OUTCOME_KEEP;
    if (sup->done_count < HS_OUTCOME_KEEP)
        sup->done_count++;""",
        """    (void)sup;""",
        "list-done.sh",
    ),
    (
        # The count parsed and then ignored: `list-done 1` prints the whole
        # ring, and a reader asking for the newest ending gets a screenful.
        "done-count-parsed-not-honoured",
        "src/control/waits.c",
        """        want = (size_t)count;""",
        """        want = HS_OUTCOME_KEEP;""",
        "list-done.sh",
    ),
    (
        # Newest first: the answer reads backwards, so the row a reader takes
        # for the oldest is the last thing that happened.
        "done-rows-newest-first",
        "src/service/outcome.c",
        """        size_t slot = (sup->done_head + HS_OUTCOME_KEEP - want + i) %
                      HS_OUTCOME_KEEP;""",
        """        size_t slot = (sup->done_head + HS_OUTCOME_KEEP - 1 - i) %
                      HS_OUTCOME_KEEP;""",
        "list-done.sh",
    ),
    (
        # The write head that never wraps: the ring silently becomes an array
        # walked off its end, and the seventeenth finish lands in the
        # supervisor's next field.
        "ring-head-never-wraps",
        "src/service/outcome.c",
        """    sup->done_head = (sup->done_head + 1) % HS_OUTCOME_KEEP;""",
        """    sup->done_head = sup->done_head + 1;""",
        "list-done.sh",
    ),
    (
        # No bound on the count: 0 answers `no outcomes` and 17 is quietly
        # clamped to the ring, so a typo looks like a smaller question.
        "done-count-unbounded",
        "src/control/waits.c",
        """            count == 0 || count > HS_OUTCOME_KEEP) {""",
        """            false) {""",
        "list-done.sh",
    ),
    (
        # A client's finish filed as the machine's: the row grows a `cause=`
        # and loses its verb, which is the view claiming a start nobody asked
        # for on behalf of a request somebody did.
        "a-request-filed-as-an-activation",
        "src/control/waits.c",
        """    o.kind = HS_OUTCOME_JOB;""",
        """    o.kind = HS_OUTCOME_ACTIVATION;""",
        "list-done.sh",
    ),
]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", default="build", help="meson build directory")
    ap.add_argument("--only", help="run a single mutation by name")
    ap.add_argument("--list", action="store_true", help="list the mutations")
    args = ap.parse_args()

    if args.list:
        for mutation in MUTATIONS:
            print(mutation[0])
        return 0

    if not os.path.isfile(os.path.join(args.build, "build.ninja")):
        print(f"{args.build}: no build.ninja; run meson setup first", file=sys.stderr)
        return 2

    dirty = mj.dirty_tree()
    if dirty:
        print(dirty, file=sys.stderr)
        return 2

    chosen = [m for m in MUTATIONS if args.only is None or m[0] == args.only]
    if not chosen:
        print(f"no mutation named {args.only}", file=sys.stderr)
        return 2

    originals = {}
    for mutation in chosen:
        path = mutation[1]
        if path not in originals:
            with open(path, encoding="utf-8") as f:
                originals[path] = f.read()

    mj.guard_sources(originals)

    manager = os.path.join(args.build, "src/helmsman")
    ctl = os.path.join(args.build, "src/helmsmanctl")

    def build_for(spec):
        """Build what this mutation's judges need; the words when that fails."""
        targets = ["src/helmsman", "src/helmsmanctl"]
        for one in spec.split("+"):
            parts = one.split(":")
            if parts[0] == "unit":
                targets.append("tests/unit/" + parts[1])
        built = mj.run(["ninja", "-C", args.build, *targets])
        if built.returncode != 0:
            return "does not compile: " + mj.why_red(built)
        return ""

    def judges_for(spec):
        """One judge, or several joined with '+': a red anywhere catches.

        They are all run, so a skip in front cannot hide a red behind it.
        """
        out = []
        for one in spec.split("+"):
            parts = one.split(":")
            if parts[0] == "unit":
                binary = os.path.join(args.build, "tests/unit", parts[1])
                out.append((one, [binary, *parts[2:]]))
            else:
                out.append((one, ["sh", "tests/integration/" + one, manager, ctl]))
        return out

    caught, survived, broke, unknown = [], [], [], []
    try:
        for name, path, old, new, script in chosen:
            source = originals[path]
            hits = source.count(old)
            if hits != 1:
                broke.append((name, f"source text found {hits} times, want 1"))
                print(f"{name:44s} broke    source text is gone", flush=True)
                continue

            with open(path, "w", encoding="utf-8") as f:
                f.write(source.replace(old, new, 1))

            err = build_for(script)
            if err:
                broke.append((name, err))
                print(f"{name:44s} broke    {err}", flush=True)
            else:
                verdict, why = mj.judge_all(judges_for(script))
                if verdict == mj.RED:
                    caught.append(name)
                    print(f"{name:44s} caught   {why}", flush=True)
                elif verdict == mj.SKIP:
                    unknown.append((name, why))
                    print(f"{name:44s} n/a      {why}", flush=True)
                else:
                    survived.append(name)
                    print(f"{name:44s} SURVIVED the suite stayed green", flush=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(source)
    finally:
        for path, text in originals.items():
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

    targets = ["src/helmsman", "src/helmsmanctl"]
    verify, seen = [], set()
    for mutation in chosen:
        spec = mutation[4]
        for one in spec.split("+"):
            parts = one.split(":")
            if parts[0] == "unit":
                targets.append("tests/unit/" + parts[1])
        if spec in seen:
            continue
        seen.add(spec)
        verify.extend(judges_for(spec))
    clean = mj.restored(args.build, targets, verify)
    if clean:
        print(clean, file=sys.stderr)
        return 2
    return mj.finish([m[0] for m in chosen], caught, survived, broke, unknown)


if __name__ == "__main__":
    sys.exit(main())
