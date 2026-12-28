# tests/mutants/exit-stats.py — 里程碑 exit-stats 的源码变异体，由 tests/mutate.py 读取
#
# 报告里的数对不对，只有真的跑一次 guest、把报告和逐条 exit 对上才看得出来，
# 所以这里全是 e2e mutant（suite=）：
#   tests/mutate.py exit-stats

STATS = "src/exit_stats.c"

MUTANTS = [
    dict(
        name="device-reads-writes-swapped",
        breaks="each device row reports reads and writes in their own columns",
        file=STATS,
        old="    fprintf(out, \" %-6s %*llu %*llu\\n\", space,\n"
            "            NUM_W, (unsigned long long)st->reads,\n"
            "            NUM_W, (unsigned long long)st->writes);\n",
        new="    fprintf(out, \" %-6s %*llu %*llu\\n\", space,\n"
            "            NUM_W, (unsigned long long)st->writes,\n"
            "            NUM_W, (unsigned long long)st->reads);\n",
        suite="exit-stats",
        case="real16: 3 IO + 1 HLT, all on dbg-port",
    ),
    dict(
        name="reason-total-zero",
        breaks="the total column is the sum of every vCPU",
        file=STATS,
        old="        total += v[i];\n",
        new="        total = 0;\n",
        suite="exit-stats",
        case="report: per-vCPU columns, device rows add up to IO/MMIO",
    ),
    dict(
        name="vcpu-count-off-by-one",
        breaks="the report header names the VM's vCPU count",
        file=STATS,
        old="    fprintf(out, \"exit-stats: %d vCPU(s), %.3f s in guest\\n\",\n"
            "            vm->nr_vcpus, seconds);\n",
        new="    fprintf(out, \"exit-stats: %d vCPU(s), %.3f s in guest\\n\",\n"
            "            vm->nr_vcpus + 1, seconds);\n",
        suite="exit-stats",
        case="report: per-vCPU columns, device rows add up to IO/MMIO",
    ),
]
