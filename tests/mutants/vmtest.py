# tests/mutants/vmtest.py — e2e 公共库 tests/vmtest.py 和 guest 里的 testagent 的源码变异体，由 tests/mutate.py 读取
#
# 这两个文件坏掉时最怕的是整套 e2e 假通过，所以大多数条目都让一种失败不再被看见。

LIB = "tests/vmtest.py"
AGENT = "tools/guest/testagent.c"
TESTS = ["tests/vmtest_test.py"]


def lib(name, breaks, old, new):
    return dict(name=name, breaks=breaks, file=LIB, old=old, new=new, tests=TESTS)


def agent(name, breaks, old, new):
    return dict(name=name, breaks=breaks, file=AGENT, old=old, new=new, tests=TESTS)


MUTANTS = [
    lib("ignore-exit-code", "a command that fails in the guest fails the case",
        "        if check and self.rc:\n", "        if False:\n"),
    lib("swallow-suite-errors", "an exception in a case counts as a failure",
        "            c.fail(traceback.format_exc())\n", "            pass\n"),
    lib("exit-0-with-failures", "a suite with failed cases exits with 1",
        "        return 1 if self.failed else 0\n", "        return 0\n"),
    lib("eq-always-true", "eq compares",
        "        if got != want:\n", "        if False:\n"),
    lib("has-always-true", "has looks for the text",
        "        if text not in getattr(stream, \"text\", stream):\n", "        if False:\n"),
    lib("dead-guest-waits", "a guest that is gone ends the wait for its commands",
        "            self._lose_commands(why)\n", ""),
    lib("lost-output-waits", "the output of a lost command has an end",
        "                c.out.close()\n                c.err.close()\n", ""),
    lib("reset-keeps-commands", "a reset ends the commands of the old boot",
        "                self._lose_commands(\"the guest was reset\")\n", ""),
    lib("reset-goes-unnoticed", "a guest that resets by itself fails the suite",
        "                if not self.resetting:\n", "                if False:\n"),
    lib("reset-cuts-a-frame", "a frame that the reset cut off does not swallow what follows",
        "            if (self.resetting or not self.ready) and self.HELLO in buf:\n",
        "            if not self.ready and self.HELLO in buf:\n"),
    lib("bytes-before-the-greeting", "what the kernel writes to the port before the agent starts is skipped",
        "                buf = buf[buf.index(self.HELLO):]\n            elif not self.ready:\n"
        "                continue\n", "                pass\n"),
    lib("reboot-does-not-wait", "after reboot() the new agent answers",
        "            self.cond.wait_for(lambda: not self.resetting or self.gone, timeout)\n"
        "            if self.resetting:\n", "            if False:\n"),
    lib("monitor-error-ignored", "a monitor command that ends with ERR fails the case",
        "        if check and end != \"OK\":\n", "        if False:\n"),
    lib("refusal-exit-code", "a refused command line has to end with 1",
        "            self.eq(\"exit code\", p.wait(), 1)\n", "            p.wait()\n"),
    lib("refusal-stdout-unchecked", "a refused command line prints nothing on stdout",
        "            self.eq(\"stdout\", p.out.text, \"\")\n", ""),
    lib("setup-errors-unreported", "a failure outside the cases is reported like any other",
        "            with t.case(\"outside the cases\"):\n                raise e\n", "            raise e\n"),
    lib("closed-before-last-line", "text without a line end reaches the transcript",
        "            self.log(len(self.text))\n", ""),
    lib("decode-each-chunk", "a character that arrives in two pieces stays whole",
        "self.decoder.decode(data)", "data.decode(\"utf-8\", \"replace\")"),
    lib("leave-processes", "processes end with the suite",
        "        t.on_exit(self.kill)\n", ""),
    lib("stdin-not-passed", "a suite that asks for a stdin pipe gets it",
        "stdin=stdin, stdout=subprocess.PIPE", "stdin=subprocess.DEVNULL, stdout=subprocess.PIPE"),
    lib("leave-namespaces", "daemons in a namespace end with a suite that was killed",
        "\"unshare\", \"-Urnmpf\", \"--kill-child\", \"sh\"", "\"unshare\", \"-Urnmf\", \"sh\""),
    agent("stderr-to-stdout", "stderr is reported apart from stdout",
          "        dup2(err[1], 2);\n", "        dup2(out[1], 2);\n"),
    agent("exit-before-output", "all output of a command comes before its exit code",
          "        while (relay(j, i))\n            ;\n", ""),
    agent("greet-once", "a greeting that nobody heard is repeated",
          "heard ? -1 : HELLO_MS", "-1"),
    agent("signal-as-0", "death by a signal is not success",
          "WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status)", "WEXITSTATUS(status)"),
    agent("one-frame-per-read", "frames that arrive together are all handled",
          "    while (have >= HEAD) {\n", "    if (have >= HEAD) {\n"),
    agent("wait-for-background", "a background process does not delay the end of a command",
          "        if (j->out[i] >= 0)\n            close(j->out[i]);\n    }\n    len =",
          "        while (j->out[i] >= 0)\n            relay(j, i);\n    }\n    len ="),
]
