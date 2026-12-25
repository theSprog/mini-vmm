# tests/mutants/new-device.py — 设备类型的登记、--device 的解析，以及设备模板的源码变异体，由
# tests/mutate.py 读取
#
# 登记和解析由单元测试挡住；模板是文本，只有生成出来编译、运行才看得出对错，是 e2e mutant。

DEV = "src/devices/device.c"
TEMPLATE = "tools/device_template/device.c"
TOOL = "tools/new_device.sh"

MUTANTS = [
    dict(
        name="twins-accepted",
        breaks="two types with one name are an error, not whichever was linked first",
        file=DEV,
        old="        if (found) {\n",
        new="        if (0) {\n",
        tests=["device_test"],
    ),
    dict(
        name="prefix-matches",
        breaks="a driver name must match as a whole",
        file=DEV,
        old="        if (strcmp(__start_vmm_device_types[i]->name, name))\n",
        new="        if (strncmp(__start_vmm_device_types[i]->name, name, strlen(name)))\n",
        tests=["device_test"],
    ),
    dict(
        name="last-type-missing",
        breaks="every registered type is in the table",
        file=DEV,
        old="#define NR_DEVICE_TYPES  ((size_t)(__stop_vmm_device_types - __start_vmm_device_types))",
        new="#define NR_DEVICE_TYPES  ((size_t)(__stop_vmm_device_types - __start_vmm_device_types) - 1)",
        tests=["device_test"],
    ),
    dict(
        name="help-in-link-order",
        breaks="--device help is sorted by name",
        file=DEV,
        old="    qsort(sorted, NR_DEVICE_TYPES, sizeof(sorted[0]), by_name);\n",
        new="    (void)by_name;\n",
        tests=["device_test"],
    ),
    dict(
        name="hotplug-any-type",
        breaks="device_add takes only types that can be unplugged",
        file=DEV,
        old="    if (hotplug && !t->unplug) {",
        new="    if (0) {",
        tests=["device_test"],
    ),
    dict(
        name="commands-registered-per-type",
        breaks="the types of one device share a monitor hook, which runs once",
        file=DEV,
        old="        if (!t->monitor || monitor_seen(i))",
        new="        (void)monitor_seen;\n        if (!t->monitor)",
        tests=["device_test"],
    ),
    dict(
        name="monitor-error-dropped",
        breaks="a failed registration stops the start",
        file=DEV,
        old="            return r;\n        }\n    }\n    return VMM_OK;",
        new="        }\n    }\n    return VMM_OK;",
        tests=["device_test"],
    ),
    dict(
        name="unknown-key-ignored",
        breaks="a misspelt property is reported",
        file=DEV,
        old="    r = check_keys(&o, t);\n",
        new="    r = VMM_OK; (void)check_keys;\n",
        tests=["device_test"],
    ),
    dict(
        name="reset-after-failed-attach",
        breaks="only an attached device is reset with the machine",
        file=DEV,
        old="    if (r == VMM_OK && d->type->reset)\n",
        new="    if (d->type->reset)\n",
        tests=["device_test"],
    ),
    dict(
        name="template-wrong-id",
        breaks="the guest finds the generated device by the ID in its register header",
        file=TEMPLATE,
        old="    p->device_id  = @UPPER@_DEVICE_ID;\n",
        new="    p->device_id  = @UPPER@_DEVICE_ID + 1;\n",
        suite="new-device",
        case="它的单元测试",
    ),
    dict(
        name="template-warning",
        breaks="the generated device compiles without warnings",
        file=TEMPLATE,
        old="    (void)o;\n",
        new="    int unused;\n",
        suite="new-device",
        case="没有编译警告",
    ),
    dict(
        name="existing-name-taken",
        breaks="a name that --device already knows is refused",
        file=TOOL,
        old="    die \"a device named '$name' already exists\"\n",
        new="    :\n",
        suite="new-device",
        case="被拒绝",
    ),
]
