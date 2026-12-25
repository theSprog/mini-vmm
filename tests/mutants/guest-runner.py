# tests/mutants/guest-runner.py — 里程碑 guest-runner 的源码变异体，由 tests/mutate.py 读取
#
# 判定、对比、事件和配置检查是纯 Python，用单元测试抓；guest 里的 agent、只读共享和两轮
# 对比的接线只有真的起 guest 才看得出来，用 e2e suite 抓。
#
# e2e 的变异体要先有调试内核和发行版镜像：baseline 不允许 SKIP。
#
# 没有“--rootfs 不复制、直接挂原镜像”这一个：它会写坏测试依赖的发行版镜像。

VERDICT = "tools/guest_run/verdict.py"
KTAP = "tools/guest_run/ktap.py"
EVENTS = "tools/guest_run/events.py"
KERNEL = "tools/guest_run/kernel.py"
CLI = "tools/guest_run/guest_run.py"
PY = ["tests/guest_run/test_guest_run.py"]
E2E = "guest-runner"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **how)


MUTANTS = [
    # ---- 判定 ----
    m("report-ignored-on-success", "a kernel report fails a command that succeeded", VERDICT,
      "    if reports:\n        return verdict(\"report\"",
      "    if reports and facts.result and facts.result[0]:\n        return verdict(\"report\"",
      tests=PY),
    m("hang-looks-like-crash", "a hang and a crash are different results", VERDICT,
      'return verdict("hang", EXIT_HANG, "timed out")',
      'return verdict("crash", EXIT_CRASH, "timed out")', tests=PY),
    m("vmm-failure-is-a-crash", "a VMM that never ran the guest is the runner's problem", VERDICT,
      "        if _vmm_failed(facts):\n", "        if False:\n", tests=PY),
    m("taint-ignored", "taint catches reports the patterns do not know", VERDICT,
      "reports += [] if reports else taint_reports(facts.result[1], facts.result[2])",
      "pass", tests=PY),
    m("boot-taint-counted", "taint that was there before the test is not its fault", VERDICT,
      "    new = after & ~before\n", "    new = after\n", tests=PY),
    m("any-warning-word", "ordinary messages that say WARNING are not reports", VERDICT,
      'r"^WARNING: (?:CPU: |at |possible |suspicious |inconsistent |\\S+:\\d+ at )",',
      'r"WARNING",', tests=PY),
    m("unreached-ignored", "events that never happened prove nothing", VERDICT,
      "    if facts.unreached:\n", "    if False:\n", tests=PY),
    m("report-key-keeps-pid", "the same report in two runs is the same report", VERDICT,
      'line = re.sub(r"\\b(CPU|PID)([:#]\\s*)\\d+", r"\\1\\2N", line)', "line = line", tests=PY),
    # ---- 对比 ----
    m("baseline-failures-reported", "only what passed without events can newly fail", KTAP,
      '        if status != "ok":\n', '        if status == "skip":\n', tests=PY),
    m("missing-result-ignored", "a case that vanished has not passed", KTAP,
      '            failed.append(name + " (no result)")\n', "            pass\n", tests=PY),
    m("baseline-reports-counted", "a report the baseline also has is not new", CLI,
      'reports = [r for r in ev.reports if verdict.report_key(r) not in known]',
      "reports = ev.reports", tests=PY),
    m("unfinished-baseline-accepted", "there is nothing to compare against", CLI,
      'if base_facts.result is None or base.kind in ("hang", "runner-error"):',
      "if False:", tests=PY),
    # ---- 事件和内核配置 ----
    m("balloon-not-awaited", "the event is over when the balloon got there", EVENTS,
      'return True if actual and all(a == target for a in actual) else "; ".join(lines)',
      "return True", tests=PY),
    m("plug-not-awaited-in-guest", "plugged memory is not online yet", EVENTS,
      "    if target > before:\n        guest.wait_memtotal(",
      "    if False:\n        guest.wait_memtotal(", tests=PY),
    m("module-satisfies-option", "there are no modules in the initramfs", KERNEL,
      'enabled = {line[:-2] for line in config_text.splitlines() if line.endswith("=y")}',
      'enabled = {line[:-2] for line in config_text.splitlines() '
      'if line.endswith(("=y", "=m"))}', tests=PY),
    # ---- 只有整机运行看得到 ----
    m("programs-writable", "the guest cannot change the programs", "tools/guest_run/session.py",
      ' && mount -o remount,bind,ro "$2"', "", suite=E2E,
      case="exit status, read-only programs, writable results"),
    m("exit-status-lost", "the runner exits with the command's status",
      "tools/guest_run/guest/agent.c",
      "*status = WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);", "*status = 0;",
      suite=E2E,
      case="exit status, read-only programs, writable results"),
    m("baseline-gets-events", "the baseline run has no events", CLI,
      "baseline = run_once(job, dirs[0], initramfs, tmp, None)",
      "baseline = run_once(job, dirs[0], initramfs, tmp, steps)", suite=E2E,
      case="only the failure caused by the events is reported"),
]
