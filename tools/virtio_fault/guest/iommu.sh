# iommu.sh — virtio-iommu：它自己不搬数据，负载是它管着的一块 SATA 盘，盘上每次传输都要先后建立和
# 撤销映射

disk_node() { [ -b /dev/sda ] && echo /dev/sda; }

load_start() { until_ok disk_node > /run/disk && start_load blkcheck load /dev/sda /run/blk.state; }

load_stop() { stop_load; }

check() { until_ok disk_node > /run/disk && blkcheck verify /dev/sda /run/blk.state; }

# 关机时内核先复位 virtio-iommu。DMA-FQ 域撤销映射只把请求放进队列，由定时器稍后统一等回应，定时器在
# 复位之后才到就永远等不到，CPU 关着中断卡死（驱动里的修复叫 iommu/virtio: Add device links for
# endpoints）。换掉域时内核会等完队列里的请求，并且停掉旧域的定时器
before_shutdown() {
    for d in /sys/bus/pci/drivers/ahci/0*; do
        basename "$d" > /sys/bus/pci/drivers/ahci/unbind
        echo DMA > "/sys/bus/pci/devices/$(basename "$d")/iommu_group/type"
    done
}
