"""一次 guest 运行的判定：内核报告的识别，和把各路事实归成一个退出码。

纯函数，不碰进程和文件，所以每条规则都能用文本直接测。
"""

import re
from dataclasses import dataclass, field

# 测试自己的退出码原样返回；运行器自己的结论用这几个。测试本身返回同样的数字时，靠
# result.json 和 stderr 末尾的 verdict= 行区分
EXIT_REPORT = 120       # 内核打出了报告
EXIT_CRASH = 121        # 没等到测试结果 guest 就没了
EXIT_HANG = 122         # 超时
EXIT_RUNNER = 125       # 运行器自己没能把事情做完

# 会置 taint 位的内核事故：控制台上的措辞不认识时靠它兜底。只看测试前后新增的位：
# 加载树外模块本身就置位，有的内核启动完就带位，这些都不是测试的错
TAINT_BITS = {4: "machine check", 5: "bad page", 7: "oops", 9: "warning", 14: "soft lockup"}

_TIMESTAMP = re.compile(r"^\[\s*\d+\.\d+\]\s*(?:\[\s*[TC]\d+\]\s*)?")

# 匹配去掉时间戳后的一行。WARNING 要求从行首开始且后面是 WARN() 或 lockdep 的格式：
# 内核里有不少普通提示也带 "WARNING:" 这个词
_REPORTS = tuple(re.compile(p) for p in (
    r"\bBUG: ",
    r"\bkernel BUG at ",
    r"\bOops\b.*: ",
    r"general protection fault",
    r"[Uu]nable to handle ",
    r"^WARNING: (?:CPU: |at |possible |suspicious |inconsistent |\S+:\d+ at )",
    r"\bDEBUG_LOCKS_WARN_ON",
    r"\btrying to register non-static key",
    r"\bUBSAN: ",
    r"\b(?:KASAN|KCSAN|KFENCE|KMSAN): ",
    r"\bINFO: task .+ blocked",
    r"\bINFO: rcu\w* (?:self-)?detected",
    r"\brcu: INFO: .*(?:stall|self-detected)",
    r"\bwatchdog: .*(?:soft|hard) lockup",
    r"\bKernel panic - not syncing",
))

AGENT_ERROR = "grun-agent: error: "


def strip_timestamp(line):
    return _TIMESTAMP.sub("", line.rstrip("\r\n"))


def find_reports(console):
    """控制台日志里的内核报告，每个报告行一项，保持出现顺序。"""
    found = []
    for line in console.splitlines():
        text = strip_timestamp(line)
        if any(p.search(text) for p in _REPORTS):
            found.append(text)
    return found


def report_key(line):
    """去掉每次运行都可能不同的部分，让两次运行里的同一个报告能对上。"""
    line = re.sub(r"\b(CPU|PID)([:#]\s*)\d+", r"\1\2N", line)
    line = re.sub(r"\b0x[0-9a-f]+\b", "0xN", line)
    line = re.sub(r"\b[0-9a-f]{8,}\b", "N", line)
    line = re.sub(r"\+0xN/0xN", "", line)
    line = re.sub(r"(\S)/\d+\b(?=\s|$)", r"\1/N", line)     # comm/pid
    return re.sub(r"\btask (\S+):\d+", r"task \1:N", line)


def taint_reports(before, after):
    new = after & ~before
    names = [name for bit, name in sorted(TAINT_BITS.items()) if new & (1 << bit)]
    return ["kernel became tainted during the test: " + ", ".join(names)] if names else []


@dataclass
class Facts:
    """一次运行结束后知道的全部事实。"""
    console: str = ""
    vmm_log: str = ""
    vmm_status: int = 0             # VMM 的退出状态，被信号杀死时为负
    hung: bool = False              # 超时的时候 VMM 还在跑
    agent_error: str = ""
    result: tuple | None = None     # (测试退出码, 测试前 tainted, 测试后 tainted)
    step_errors: list = field(default_factory=list)
    unreached: list = field(default_factory=list)   # events 里从没到达的同步点


@dataclass
class Verdict:
    kind: str       # pass | fail | report | crash | hang | runner-error
    code: int
    detail: str
    reports: list = field(default_factory=list)


def _agent_error(facts):
    if facts.agent_error:
        return facts.agent_error
    for line in facts.console.splitlines():
        text = strip_timestamp(line)
        if text.startswith(AGENT_ERROR):
            return text[len(AGENT_ERROR):]
    return ""


def _vmm_failed(facts):
    """VMM 自己没跑起来（或者自己崩了），和 guest 崩溃区分开。"""
    if facts.vmm_status < 0:
        return "the VMM was killed by signal %d" % -facts.vmm_status
    if "Linux version" not in facts.console and "triple fault" not in facts.vmm_log:
        lines = [x for x in facts.vmm_log.splitlines() if x.strip()]
        return "the guest kernel never started: " + (lines[-1] if lines else "no VMM output")
    return ""


def classify(facts):
    reports = find_reports(facts.console)
    if facts.result:
        reports += [] if reports else taint_reports(facts.result[1], facts.result[2])

    def verdict(kind, code, detail):
        return Verdict(kind, code, detail, reports)

    if facts.hung:
        return verdict("hang", EXIT_HANG, "timed out")
    if _agent_error(facts):
        return verdict("runner-error", EXIT_RUNNER, _agent_error(facts))
    # 中止是运行器杀掉的 VMM（某个同步步骤做不完），这时 VMM 的退出状态说明不了什么
    aborted = facts.result is None and facts.step_errors and facts.vmm_status < 0
    if facts.result is None and not aborted:
        if _vmm_failed(facts):
            return verdict("runner-error", EXIT_RUNNER, _vmm_failed(facts))
        return verdict("crash", EXIT_CRASH, "the guest stopped without reporting a test result")
    if reports:
        return verdict("report", EXIT_REPORT, "the kernel printed %d report line(s)" % len(reports))
    if facts.step_errors:
        return verdict("runner-error", EXIT_RUNNER, facts.step_errors[0])
    assert facts.result     # 没有结果又不是中止的运行，上面已经返回
    status = facts.result[0]
    if status:
        return verdict("fail", status, "the test exited with status %d" % status)
    if facts.unreached:
        return verdict("runner-error", EXIT_RUNNER,
                       "the test never reached these sync points: " + ", ".join(facts.unreached))
    return verdict("pass", 0, "the test passed")
