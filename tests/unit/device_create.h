/* 通过真实设备类型解析属性。id 要在释放选项前复制，诊断只看本次创建。 */
#ifndef TEST_DEVICE_CREATE_H
#define TEST_DEVICE_CREATE_H

#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "devices/device.h"
#include "opts.h"

static int create(const struct vmm_device_type *type, const char *props, struct vmm_device *dev)
{
    struct opts o;
    int r;

    g_last_log[0] = 0;
    *dev = (struct vmm_device){ .type = type, .arg = "ARG" };
    if (opts_parse(&o, "--device", props, "driver") != VMM_OK)
        exit(2);
    r = type->create(&o, &dev->dev);
    dev->id = strdup(opts_get(&o, "id") ? opts_get(&o, "id") : "");
    opts_free(&o);
    return r;
}

#endif /* TEST_DEVICE_CREATE_H */
