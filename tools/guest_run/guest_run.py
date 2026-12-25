#!/usr/bin/env python3
"""guest_run.py — 一条命令在一个干净的 guest 里跑测试，以测试结果为退出码。

用法见 --help。同目录的其他模块只由这里组装。
"""

import argparse
import json
import os
import shlex
import shutil
import signal
import sys
import time
from dataclasses import asdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import events  # noqa: E402
import kernel  # noqa: E402
import ktap  # noqa: E402
import session  # noqa: E402
import verdict  # noqa: E402

DESCRIPTION = """\
Boot a fresh guest, run CMD in it and exit with its exit status.

The guest has nothing but a busybox initramfs, or a throwaway copy of --rootfs.
--programs is shared read-only at /programs (the working directory of CMD), and
/results is writable and lands in <results>/shared/. Inside the guest, CMD can
call 'grun-sync NAME' to stop at a sync point until the host has run the monitor
commands that --events lists for NAME."""

EPILOG = """\
EXIT STATUS:
  the exit status of CMD, or:
  120  the guest kernel printed a report (BUG, WARNING, Oops, lockdep, ...),
       even if CMD succeeded
  121  the guest crashed or stopped before CMD finished
  122  timeout
  125  the runner could not do its job (bad setup, VMM failure, a sync step that
       did not complete, a point in --events that was never reached)
  The last line on stderr is 'guest-run: verdict=... exit=N results=DIR', which
  tells these apart from a CMD that exits with the same number.
  With --compare: 0 when the run with events fails nothing that passed without
  them; 1 for new test failures; 120/121/122/125 as above.

RESULTS DIRECTORY:
  console.log (guest kernel log), output.log (stdout and stderr of CMD),
  result.json, repro.sh, kernel.config, monitor.log, vmm.log, registers.txt
  (timeouts only), shared/.
  A process in the guest forwards the output of CMD, so what CMD printed just
  before a crash may be missing from output.log. A marker written to /dev/kmsg
  reaches console.log.

EVENTS FILE:
  one 'POINT MONITOR-COMMAND' per line, run in order when the guest reaches
  POINT. 'balloon MiB' and 'virtio-mem ID MiB' also wait until the guest memory
  has really changed. Add the devices with --device.

EXAMPLE:
  tools/guest_run/guest_run.py --programs tests/mine -- ./run.sh
  tools/guest_run/guest_run.py --kernel ~/build/next --rootfs disk.img --mem 1G \\
      --device virtio-mem-pci,id=mem0,size=512M --events hotplug.events --compare \\
      --programs tests/mine -- ./run.sh
"""


# --device 引用的后端，原样交给 VMM
BACKENDS = ("drive", "netdev", "chardev")


class Parser(argparse.ArgumentParser):
    def error(self, message):
        self.print_usage(sys.stderr)
        print("guest-run: %s (see --help)" % message, file=sys.stderr)
        sys.exit(verdict.EXIT_RUNNER)


def parse_args(argv):
    p = Parser(prog="guest_run.py", description=DESCRIPTION, epilog=EPILOG,
               formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--kernel", metavar="PATH",
                   default=os.path.join(session.ROOT, "guest-kernel"),
                   help="kernel build directory or image (default: guest-kernel/)")
    p.add_argument("--programs", metavar="DIR", help="test programs, read-only in the guest")
    p.add_argument("--results", metavar="DIR",
                   help="output directory (default: a new one under build/guest-run/)")
    p.add_argument("--rootfs", metavar="IMAGE",
                   help="raw ext4 image used as / through a throwaway copy")
    p.add_argument("--mem", default="512M", help="guest memory (default: %(default)s)")
    p.add_argument("--smp", type=int, default=2, help="vCPUs (default: %(default)s)")
    p.add_argument("--device", action="append", default=[], metavar="SPEC",
                   help="extra VMM --device, may be repeated")
    for name in BACKENDS:
        p.add_argument("--" + name, action="append", default=[], metavar="SPEC",
                       help="VMM --%s for a --device, may be repeated" % name)
    p.add_argument("--vsock-path", metavar="PATH",
                   help="where to put the unix socket of the vsock device (id=grunvsock): the "
                        "guest reaches a host program listening on PATH_PORT as port PORT")
    p.add_argument("--append", default="", help="extra kernel command line")
    p.add_argument("--events", metavar="FILE", help="monitor commands to run at sync points")
    p.add_argument("--compare", action="store_true",
                   help="run without events first, then with; report what only fails with them")
    p.add_argument("--timeout", type=float, default=600, metavar="S",
                   help="give up on a run after S seconds (default: %(default)s)")
    p.add_argument("--step-timeout", type=float, default=120, metavar="S",
                   help="give up on a sync step after S seconds (default: %(default)s)")
    p.add_argument("command", nargs=argparse.REMAINDER, metavar="-- CMD [ARG...]")
    args = p.parse_args(argv)
    if args.command[:1] == ["--"]:
        args.command = args.command[1:]
    if not args.command:
        p.error("no command to run")
    if args.compare and not args.events:
        p.error("--compare needs --events")
    for name in ("programs", "results", "rootfs", "events", "vsock_path"):
        value = getattr(args, name)
        if value:
            setattr(args, name, os.path.abspath(value))
    if args.programs and not os.path.isdir(args.programs):
        p.error("--programs is not a directory: %s" % args.programs)
    if args.rootfs and not os.path.isfile(args.rootfs):
        p.error("--rootfs is not a file: %s" % args.rootfs)
    return args


def load_events(path):
    if not path:
        return None
    try:
        with open(path) as f:
            return events.parse(f.read())
    except (OSError, ValueError) as e:
        raise session.SetupError(str(e)) from e


def check_kernel(args, steps):
    """在启动之前就说清内核缺什么，而不是让 guest 起来之后等到超时。"""
    try:
        found = kernel.locate(args.kernel)
    except ValueError as e:
        raise session.SetupError(str(e)) from e
    features = {command[0] for commands in (steps or {}).values() for command in commands}
    if args.rootfs:
        features.add("rootfs")
    if not found.config:
        print("guest-run: no .config next to %s, not checking the kernel options" % found.image,
              file=sys.stderr)
        return found
    with open(found.config) as f:
        missing = kernel.missing_options(f.read(), features)
    if missing:
        raise session.SetupError("the kernel lacks options the runner needs built in: %s (%s)"
                                 % (", ".join(missing), found.config))
    return found


def results_dir(path):
    if not path:
        path = os.path.join(session.ROOT, "build", "guest-run",
                            "%s-%d" % (time.strftime("%Y%m%d-%H%M%S"), os.getpid()))
    os.makedirs(path, exist_ok=True)
    return path


def vmm_args(args):
    """额外的设备和它们的后端，写成 VMM 的命令行。"""
    return [word for name in BACKENDS + ("device",) for spec in getattr(args, name)
            for word in ("--" + name, spec)]


def write_repro(args, found, outdir):
    """记下能重跑同一件事的命令。"""
    command = [sys.executable, os.path.abspath(__file__), "--kernel", found.image,
               "--mem", args.mem, "--smp", str(args.smp),
               "--timeout", str(args.timeout), "--step-timeout", str(args.step_timeout)]
    for name in ("programs", "rootfs", "events"):
        if getattr(args, name):
            command += ["--" + name, getattr(args, name)]
    command += vmm_args(args)
    if args.vsock_path:
        command += ["--vsock-path", args.vsock_path]
    if args.append:
        command += ["--append", args.append]
    if args.compare:
        command.append("--compare")
    command += ["--"] + args.command
    path = os.path.join(outdir, "repro.sh")
    with open(path, "w") as f:
        f.write("#!/bin/sh\n# kernel release: %s\n# kernel commit: %s\n"
                % (found.release or "unknown", found.commit or "unknown"))
        f.write("# kernel config: kernel.config next to this file\n")
        f.write("exec %s\n" % shlex.join(command))
    os.chmod(path, 0o755)
    if found.config:
        shutil.copyfile(found.config, os.path.join(outdir, "kernel.config"))


def write_result(outdir, result):
    with open(os.path.join(outdir, "result.json"), "w") as f:
        json.dump(result, f, indent=2)
        f.write("\n")


def run_once(job, outdir, initramfs, tmp, steps):
    """一轮：返回 (Verdict, Facts)，并写这一轮的 result.json。"""
    os.makedirs(outdir, exist_ok=True)
    facts = session.Session(job, outdir, initramfs, tmp, steps).run()
    result = verdict.classify(facts)
    write_result(outdir, dict(asdict(result), test_status=facts.result and facts.result[0],
                              step_errors=facts.step_errors, unreached=facts.unreached))
    return result, facts


def _ktap_of(outdir):
    with open(os.path.join(outdir, "output.log"), errors="replace") as f:
        return ktap.parse(f.read())


def compare_runs(baseline, with_events, dirs):
    """两轮的差别归成一个 Verdict。"""
    base, base_facts = baseline
    ev, ev_facts = with_events
    if base_facts.result is None or base.kind in ("hang", "runner-error"):
        return verdict.Verdict("runner-error", verdict.EXIT_RUNNER,
                               "the baseline run did not finish: " + base.detail), {}
    failed, skipped = ktap.compare(_ktap_of(dirs[0]), _ktap_of(dirs[1]))
    known = {verdict.report_key(r) for r in base.reports}
    reports = [r for r in ev.reports if verdict.report_key(r) not in known]
    extra = {"new_failures": failed, "new_skips": skipped, "new_reports": reports,
             "baseline_status": base_facts.result[0],
             "events_status": ev_facts.result and ev_facts.result[0]}
    if ev.kind in ("hang", "crash", "runner-error"):
        return ev, extra
    if reports:
        return verdict.Verdict("report", verdict.EXIT_REPORT, reports[0], reports), extra
    if ev_facts.result is None:     # 同步步骤没做完，那一轮被运行器中止
        return verdict.Verdict("runner-error", verdict.EXIT_RUNNER, ev_facts.step_errors[0]), extra
    status_failed = base_facts.result[0] == 0 and ev_facts.result[0] != 0
    if failed or status_failed:
        detail = failed[0] if failed else "exit status %d, 0 without events" % ev_facts.result[0]
        return verdict.Verdict("fail", 1, "fails only with events: " + detail), extra
    if ev_facts.unreached and ev_facts.result[0] == 0:
        return ev, extra
    return verdict.Verdict("pass", 0, "no additional failures with events"), extra


def run(args):
    steps = load_events(args.events)
    found = check_kernel(args, steps)
    if not os.access(session.VMM, os.X_OK):
        raise session.SetupError("%s is missing, run 'make' first" % session.VMM)
    outdir = results_dir(args.results)
    write_repro(args, found, outdir)
    job = session.Job(args.command, found.image, args.mem, args.smp, args.programs, args.rootfs,
                      vmm_args(args), args.vsock_path, args.append, args.timeout,
                      args.step_timeout)
    tmp = session.make_tmp()
    try:
        initramfs = session.build_initramfs(tmp)
        if not args.compare:
            return run_once(job, outdir, initramfs, tmp, steps)[0], outdir
        dirs = [os.path.join(outdir, name) for name in ("baseline", "events")]
        print("guest-run: baseline run, without events", file=sys.stderr)
        baseline = run_once(job, dirs[0], initramfs, tmp, None)
        print("guest-run: run with events", file=sys.stderr)
        with_events = run_once(job, dirs[1], initramfs, tmp, steps)
        result, extra = compare_runs(baseline, with_events, dirs)
        write_result(outdir, dict(asdict(result), **extra))
        for line in extra.get("new_failures", []):
            print("guest-run: new failure: %s" % line, file=sys.stderr)
        for line in extra.get("new_skips", []):
            print("guest-run: newly skipped: %s" % line, file=sys.stderr)
        return result, outdir
    finally:
        session.remove_tmp(tmp)


def main(argv):
    args = parse_args(argv)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(verdict.EXIT_RUNNER))
    try:
        result, outdir = run(args)
    except session.SetupError as e:
        print("guest-run: %s" % e, file=sys.stderr)
        print("guest-run: verdict=runner-error exit=%d" % verdict.EXIT_RUNNER, file=sys.stderr)
        return verdict.EXIT_RUNNER
    for report in result.reports:
        print("guest-run: kernel report: %s" % report, file=sys.stderr)
    print("guest-run: %s" % result.detail, file=sys.stderr)
    print("guest-run: verdict=%s exit=%d results=%s" % (result.kind, result.code, outdir),
          file=sys.stderr)
    return result.code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
