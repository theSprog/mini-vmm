# iommu.sh — virtio-iommu：它自己不搬数据，负载是它管着的一块 SATA 盘，盘上每次传输都要先后建立和
# 撤销映射

disk_node() { [ -b /dev/sda ] && echo /dev/sda; }

load_start() { until_ok disk_node > /run/disk && start_load blkcheck load /dev/sda /run/blk.state; }

load_stop() { stop_load; }

check() { until_ok disk_node > /run/disk && blkcheck verify /dev/sda /run/blk.state; }
