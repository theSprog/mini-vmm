# vsock.sh — vsock 设备。guest 里只能有一个，所以被测的就是运行器自己用的那个

DUT_SLOT=first
OPS_KEEPING_LOAD="none cpus"

load_start() { start_load echocheck load vsock 2 5000; }

load_stop() { stop_load; }

check() { echocheck verify vsock 2 5000; }
