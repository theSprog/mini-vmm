#!/usr/bin/env bash
# tests/offline/runner.sh — 测试入口自测：卡死的 suite 被停下并留下现场，不误报；CPU 名额；汇总；mutant 的判定；e2e 的公共库
#
# 用例在 tests/runner_test.py 和 tests/vmtest_test.py，后者检查 e2e 的公共库会不会假通过。卡死报警平时从不触发，坏了也没有人会发现，所以用几个故意卡住的
# 小程序检查它。
#
# 用法：./tests/offline/runner.sh

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

auto_tests() {
head1 "测试入口"
run_case "runner_test.py" python3 "$ROOT/tests/runner_test.py"
expect_rc 0
expect_re '^Ran [1-9][0-9]* tests'
end_case

run_case "vmtest_test.py" python3 "$ROOT/tests/vmtest_test.py"
expect_rc 0
expect_re '^Ran [1-9][0-9]* tests'
end_case
}

offline_main "$@"
