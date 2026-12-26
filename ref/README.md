# ref — 入库的规范与手册

里程碑 `参考` 字段里拿不到稳定在线副本、又要反复查阅的硬件手册放在这里。厂商常常改链接或给下载加访问限制，入库后实现和笔记里引用的章节号始终对应同一份文件。VirtIO spec 也入库，因为它的章节号随版本变：网卡的 Device Operation 在 1.3 里是 5.1.6，在 1.4 里是 5.1.9，所以引用时写小节标题，或者写明版本。Linux 头文件、内核源码这类随手可查的资料不入库。

| 文件 | 文档 | 用于 | 来源 | sha256 |
|---|---|---|---|---|
| `8254x_GBe_SDM.pdf` | Intel 8254x Family of Gigabit Ethernet Controllers Software Developer's Manual（doc 317453），410 页，覆盖 82540EM | emu-net | Intel 原链接 `pcie-gbe-controllers-open-source-manual.pdf` 对脚本下载返回 403，取自 MIT 6.828 镜像 `https://pdos.csail.mit.edu/6.828/2019/readings/hardware/8254x_GBe_SDM.pdf` | `aa6ea7ee1484dcd431a7ca67d2ec5151b006ca3bfbe741c98e14e34edaefdb4b` |
| `93XX46_EEPROM_DS21749H.pdf` | Microchip 93AA46/93LC46/93C46 1K Microwire Serial EEPROM 数据手册（DS21749H） | emu-net：82540EM 外挂的 64 字 EEPROM，EECD 位操作的时序 | `https://ww1.microchip.com/downloads/en/DeviceDoc/21749H.pdf` | `8d358ab574f3ba93b59b60895c3b5e418499275669d3b6d643c899c87dee6780` |
| `serial-ata-ahci-spec-rev1-3-1.pdf` | Serial ATA AHCI 1.3.1 Specification，137 页 | emu-blk：HBA 与端口寄存器、命令列表、命令表、PRDT、Received FIS 区、中断 | Intel 原链接 `https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/serial-ata-ahci-spec-rev1-3-1.pdf` 对脚本下载返回 403，取自 UW CSE 451 镜像 `https://courses.cs.washington.edu/courses/cse451/21sp/readings/ahci.pdf` | `3bbd4b7fc7dbef60948f3e56575d860ffc02a4d3571a20cd757aa2b22fa8e56a` |
| `SerialATA_Revision_3_0_Gold.pdf` | Serial ATA Revision 3.0 Gold，663 页 | emu-blk：FIS 的字节布局（第 10.3 节）和设备签名。AHCI 规范只规定 FIS 放在内存的哪个偏移，FIS 的内容由这份定义 | SATA-IO `https://sata-io.org/system/files/specifications/SerialATA_Revision_3_0_Gold.pdf` | `44f97a66a8aab2df66e7193bdc85b6c9dfe120fb693026d2d65ee0c3b9c64fb0` |
| `ATA8-ACS_d1699r4a.pdf` | T13/1699-D ATA8-ACS 工作草案 Revision 4a，462 页 | emu-blk：IDENTIFY DEVICE 数据各 word、READ/WRITE DMA EXT 与 FLUSH CACHE EXT 的语义和状态位 | T13 的草案下载需要登录，取自 Georgia Tech CS3210 镜像 `https://tc.gtisc.gatech.edu/cs3210/2016/fall/r/hardware/ATA8-ACS.pdf` | `b76fcd8fbbb47c2d2ac4f197fb00c6a95ad199d702e26f8744b941d2b91333ac` |
| `PCI_Local_Bus_3.0.pdf` | PCI Local Bus Specification Revision 3.0，344 页 | pci-bus：配置空间头、命令寄存器、BAR、capability 链（第 6.1-6.7 节）；pci-msi：MSI capability 的布局、MSI 与 INTx 的互斥、消息的发送（第 6.8 节）；pci-msix 用同一份的第 6.8.2 节 | PCI-SIG 只对会员提供下载，取自 `https://lekensteyn.nl/files/docs/PCI_SPEV_V3_0.pdf` | `74d05cd79ae9cb1c38e89669c5f5735e521d7e209f03eef11168a5c2f6771019` |
| `82093AA_IOAPIC_290566.pdf` | Intel 82093AA I/O Advanced Programmable Interrupt Controller (IOAPIC) 数据手册（order 290566-001，PRELIMINARY），20 页 | split-irqchip：IOREGSEL/IOWIN、ID/VER/ARB、重定向表各位、remote IRR 与电平中断的 EOI | Intel 已下架，取自 MIT 6.828 镜像 `https://pdos.csail.mit.edu/6.828/2018/readings/ia32/ioapic.pdf` | `0fdf5f2631181d3093ff2feb31d599f7f3714ab70d162357c97f0704c4fe9c84` |
| `8259A_PIC_231468.pdf` | Intel 8259A Programmable Interrupt Controller 数据手册（order 231468-003），24 页 | split-irqchip：ICW1-4、OCW1-3、优先级与 EOI、级联、poll | 取自 MIT 6.828 镜像 `https://pdos.csail.mit.edu/6.828/2018/readings/hardware/8259A.pdf` | `c15120c15ca70152d6432b8b0adaedc184973cc970129a6f499e4953f5594674` |
| `82C54_PIT_231244.pdf` | Intel 82C54 CHMOS Programmable Interval Timer 数据手册（order 231244-006），18 页。82C54 是 8254 的 CHMOS 版本，编程接口相同 | split-irqchip：控制字、六种计数模式、锁存与 read-back、门控 | 取自 MIT 6.828 镜像 `https://pdos.csail.mit.edu/6.828/2018/readings/hardware/82C54.pdf` | `27365597189e604133b92b0258af4e942870c4e2a18dde596b804938e624eb94` |
| `82371AB_PIIX4_290562.pdf` | Intel 82371AB PCI-ISA IDE Xcelerator (PIIX4) 数据手册（order 290562-001），254 页 | split-irqchip：ELCR1/ELCR2（4.2.2.9 起，端口 0x4D0/0x4D1），NMISC（4.2.4.1，端口 0x61 的扬声器门控与 OUT2 回读）。这两组寄存器由南桥定义，不在 8259A、8254 的手册里 | Intel 原链接 `https://www.intel.com/Assets/PDF/datasheet/290562.pdf` 对脚本下载返回 403，取自 Internet Archive 的 Intel 原文件 `https://web.archive.org/web/2016id_/http://www.intel.com/Assets/PDF/datasheet/290562.pdf` | `93e3900796fee17c1294fceaf7215a2be4f707a79a6c7a6ae3d3cacf29665362` |
| `virtio-v1.4-cs01.pdf` | OASIS Virtual I/O Device (VIRTIO) Version 1.4，Committee Specification 01 | 所有 virtio、vhost 里程碑 | `https://docs.oasis-open.org/virtio/virtio/v1.4/cs01/virtio-v1.4-cs01.pdf` | `497b7b989b5161444e87866c264a46be90911b8f4738eadf4dd4f52eb37c8727` |
| `ACPI_Spec_6_5_Aug29.pdf` | Advanced Configuration and Power Interface (ACPI) Specification Release 6.5（UEFI Forum），1126 页 | acpi-events：PM1 事件与控制寄存器（4.8.1、4.8.3）、固定电源按钮（4.8.2.2.1）、睡眠控制寄存器（4.8.3.7）、FADT 的 SCI_INT 与 PWR_BUTTON 标志（5.2.9）、MADT 中断源覆盖（5.2.12.5）；后续 cpu-hotplug、mem-hotplug 的 GPE 与设备通知也查这份 | `https://uefi.org/sites/default/files/resources/ACPI_Spec_6_5_Aug29.pdf`，站点用 Cloudflare 人机验证挡住脚本下载，需要在浏览器里下载 | `9cbe9f1767a29eb42289fd915286c80a9d3793bccb938bd50dfbc590645f3fcc` |
| `SCSI_Commands_Reference_100293068J.pdf` | Seagate SCSI Commands Reference Manual（100293068 Rev. J），518 页：命令的 CDB 与返回数据、mode page、VPD page、sense data | virtio-scsi、usb-xhci。SCSI 的正式标准（SPC、SBC）由 T10 出版，草案下载需要会员；这本手册逐命令给出同样的字段 | `https://www.seagate.com/files/staticfiles/support/docs/manual/Interface%20manuals/100293068j.pdf` | `38034051d46f3116bd5385110959f5d8751533ff175ffe0ec7e44a8f78acd019` |
| `9p/9P2000.html` | Plan 9 File Protocol, 9P2000，由 Plan 9 手册第 5 节整理成的规范 | virtio-9p：fid、walk、version 等基本消息的语义 | `https://ericvh.github.io/9p-rfc/rfc9p2000.html` | `e2ed084ddf1304e6d9db50d85fd8684182cf3b9392d6eb7110d8342f706ca75e` |
| `9p/9P2000.L-diod.md` | diod 服务端附带的 9P2000.L 消息说明。9P2000.L 没有正式规范，和 Linux 的 `net/9p/client.c` 不一致时以后者为准，因为它就是 guest 里的客户端 | virtio-9p：`.L` 各消息的字段 | `https://raw.githubusercontent.com/chaos/diod/master/protocol.md` | `822399d3395a0782ca57ce2891ac77c3f173194bbbea1312758cd67074fca3be` |

## rfc/

用户态网络协议栈（`usernet-*`）用到的 RFC，取自 `https://www.rfc-editor.org/rfc/rfcN.txt`。RFC 发布之后内容不再改变，编号就是版本，所以不列校验和。入库是为了离线查阅，也让代码注释里引用的章节号总能对上。

| 主题 | RFC |
|---|---|
| 以太网与 ARP | 826 |
| IPv4、ICMP、校验和、重组 | 791、792、1071、815、1191（路径 MTU） |
| 主机要求（IP、ICMP、UDP、TCP 在一台主机上必须怎样做） | 1122 |
| UDP、DHCP、DNS | 768、2131、2132、951 与 1542（BOOTP，DHCP 沿用它的消息格式）、1035 |
| TCP 主规范与 MSS | 9293 |
| TCP 重传、拥塞控制 | 6298、5681、9438（CUBIC）、2018 与 6675（SACK） |
| TCP 窗口扩大、时间戳 | 7323 |
| NAT 的行为要求（映射、过滤、超时） | 4787（UDP）、5382（TCP）、5508（ICMP） |
| IPv6 | 8200、4443（ICMPv6）、4861（邻居发现）、4862（无状态地址配置）、8106（路由通告里的 DNS 服务器）、8201（路径 MTU） |

换版本时更新 sha256，并检查代码注释里引用的章节号是否还对得上。
