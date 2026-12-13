# RT-Thread SMP多核处理器中断响应时间测试

该文件夹包含测试代码，RT-Thread配置和RT-Thread 5.3.0版本中64位树莓派4B板级支持包（BSP）的一部分（`drivers`文件夹）。RT-Thread版本更新时`drivers`文件夹可能更新，请确认上游`rt-thread/bsp/raspberry-pi/raspi4-64`文件夹。

注意：RT-Thread 5.3.0发布版本中CPU核使用统计逻辑存在问题，代码会显示无论测试目标负载为多少，实际测量负载均为100%。需要手工复制拉取请求 https://github.com/RT-Thread/rt-thread/pull/12001 中的改动，或是更新到该请求合并后的master/发布版本。

## 1. 编译说明

编译前需安装64位ARM none-elf工具链[1]，并在`rtconfig.py`中更改EXEC_PATH指向工具链位置，例如：

```
EXEC_PATH = r'/opt/arm-gnu-toolchain-15.3.rel2-x86_64-aarch64-none-elf/bin'
```

也可定义环境变量`RTT_EXEC_PATH`，不更改。

将整个文件夹复制到`rt-thread/bsp/raspberry-pi`中即可准备编译。

在命令行下进入到目录中，运行以下命令：

```
scons
```

来编译这个板级支持包。如果编译正确无误，会产生`rtthread.elf`，`rtthread.bin`文件。

如需全新编译，清理编译输出：

```
scons -c
```

## 2. 环境搭建
### 2.1 准备好串口线

目前版本是使用raspi4的GPIO 14, GPIO 15来作路口输出，连线情况如下图所示[2]：

![raspiconsole](./misc/raspberrypi-console.png)

串口参数：115200 8N1，硬件和软件流控为关。

### 2.2 SD卡运行

BSP不支持树莓派直接加载运行，需要使用u-boot加载。

**1.准备SD卡**

参考树莓派Imager工具[3]直接格式化核准备SD卡。

查看`lsblk`输出，确定SD卡路径，如`/dev/sdb`。

卸载SD卡上已挂载的文件系统，例如`sudo umount /dev/sdb1`。

通过fdisk修改分区表，创建一个256MB的`BOOT`文件系统，其余空间创建第二个`ROOTFS`文件系统：

```
$ sudo fdisk /dev/sdb
[sudo] password for <user>: 

Welcome to fdisk (util-linux 2.39.3).
Changes will remain in memory only, until you decide to write them.
Be careful before using the write command.

This disk is currently in use - repartitioning is probably a bad idea.
It's recommended to umount all file systems, and swapoff all swap
partitions on this disk.


Command (m for help): o

Created a new DOS (MBR) disklabel with disk identifier 0x0c610a8c.
The device contains 'gpt' signature and it will be removed by a write command. See fdisk(8) man page and --wipe option for more details.

Command (m for help): n
Partition type
   p   primary (0 primary, 0 extended, 4 free)
   e   extended (container for logical partitions)
Select (default p): p
Partition number (1-4, default 1): 1
First sector (2048-62521343, default 2048): 
Last sector, +/-sectors or +/-size{K,M,G,T,P} (2048-62521343, default 62521343): +256M

Created a new partition 1 of type 'Linux' and of size 256 MiB.
Partition #1 contains a vfat signature.

Do you want to remove the signature? [Y]es/[N]o: Y

The signature will be removed by a write command.

Command (m for help): t
Selected partition 1
Hex code or alias (type L to list all): c
Changed type of partition 'Linux' to 'W95 FAT32 (LBA)'.

Command (m for help): n
Partition type
   p   primary (1 primary, 0 extended, 3 free)
   e   extended (container for logical partitions)
Select (default p): p
Partition number (2-4, default 2): 2
First sector (526336-62521343, default 526336): 
Last sector, +/-sectors or +/-size{K,M,G,T,P} (526336-62521343, default 62521343): 

Created a new partition 2 of type 'Linux' and of size 29.6 GiB.

Command (m for help): w
The partition table has been altered.
Failed to remove partition 2 from system: Device or resource busy
Failed to update system information about partition 1: Device or resource busy
Failed to add partition 2 to system: Device or resource busy

The kernel still uses the old partitions. The new table will be used at the next reboot. 
Syncing disks.
```

格式化分区：

```
sudo mkfs.vfat -F 32 -n "BOOT" /dev/sdb1
sudo mkfs.ext4 -L "ROOTFS" /dev/sdb2
```

接下来拔插SD卡，让系统自动挂载文件系统。

**2.复制u-boot和树莓派文件**

此bsp的`misc`下可以找到 [u-boot64.bin](./misc/u-boot64.bin)和[config.txt](./misc/config.txt)两个文件，将它们复制到`BOOT`文件系统中（例如`/media/<user>/BOOT`）。

下载树莓派4B的固件文件[4]到`BOOT`文件系统中，需要的文件：`bcm2711-rpi-4-b.dtb`，`fixup4.dat`和`start4.elf`。

**3.配置u-boot自动加载**

将`misc`下的`boot.cmd`文件转换为`boot.scr`脚本文件放入`BOOT`文件系统中：

```
mkimage -A arm64 -O linux -T script -C none -d ./misc/boot.cmd /media/<usr>/BOOT/boot.scr
```

接下来第4步首次启动u-boot时输入回车键打断，执行下面的命令：

```
U-Boot> setenv bootcmd "fatload mmc 0:1 0x3000000 boot.scr; source 0x3000000"
U-Boot> saveenv
Saving Environment to FAT... OK
```

这样u-boot就能够每次启动都自动加载`rtthread.bin`。

运行reset命令重置。

## 3. 运行

每次编译后，将`rtthread.bin`复制到SD卡`BOOT`中。将SD卡插入树莓派背面的卡槽，上电。

测试将花费几分钟时间，测试结果输出样例：

```
================================================
  RT-Thread ARM 4-core preemption latency test
================================================
Configured CPUs     : 4
Counter frequency   : 54000000 Hz
Producer priority   : 2
Consumer priority   : 1
Load priority       : 3
Producer pacing     : 1 ms
RT-Thread tick rate : 1000 Hz
Samples/core/load   : 50000 (+ 100 warm-up)
Load levels         : 0% 25% 50% 75% 90%

================ PINNED CONSUMERS ================

--- Requested CPU load: 0% ---
Producer core 0 | requested load 0% | measured load 0.0% | Handoff statistics (50000 samples):
  min     : 92 ticks, 1703 ns
  max     : 247 ticks, 4574 ns
  average : 166 ticks, 3074 ns
  median  : 158 ticks, 2925 ns
  std dev : 18.457 ticks
  P95     : 190 ticks, 3518 ns
  P99.7   : 216 ticks, 4000 ns
Same-core statistics (50000 samples):
  min     : 92 ticks, 1703 ns
  max     : 247 ticks, 4574 ns
  average : 166 ticks, 3074 ns
  median  : 158 ticks, 2925 ns
  std dev : 18.457 ticks
  P95     : 190 ticks, 3518 ns
  P99.7   : 216 ticks, 4000 ns
Cross-core statistics: no samples
Consumer CPU distribution (measured samples):
  Core 0            : 50000
  Core 1            : 0
  Core 2            : 0
  Core 3            : 0
  Same-core handoffs  : 50000
  Cross-core handoffs : 0
...
...
================ UNPINNED CONSUMERS ================
...
...
Producer core 3 | requested load 90% | measured load 90.9% | Handoff statistics (50000 samples):
  min     : 275 ticks, 5092 ns
  max     : 2203 ticks, 40796 ns
  average : 733 ticks, 13574 ns
  median  : 693 ticks, 12833 ns
  std dev : 227.053 ticks
  P95     : 1037 ticks, 19203 ns
  P99.7   : 1360 ticks, 25185 ns
Same-core statistics (10993 samples):
  min     : 275 ticks, 5092 ns
  max     : 2039 ticks, 37759 ns
  average : 481 ticks, 8907 ns
  median  : 418 ticks, 7740 ns
  std dev : 219.253 ticks
  P95     : 954 ticks, 17666 ns
  P99.7   : 1360 ticks, 25185 ns
Cross-core statistics (39007 samples):
  min     : 438 ticks, 8111 ns
  max     : 2203 ticks, 40796 ns
  average : 804 ticks, 14888 ns
  median  : 757 ticks, 14018 ns
  std dev : 171.934 ticks
  P95     : 1039 ticks, 19240 ns
  P99.7   : 1359 ticks, 25166 ns
Consumer CPU distribution (measured samples):
  Core 0            : 14976
  Core 1            : 11707
  Core 2            : 12324
  Core 3            : 10993
  Same-core handoffs  : 10993
  Cross-core handoffs : 39007
```

## 4. 参考链接

[1] https://gitlab.arm.com/tooling/gnu-toolchains-for-arm
[2] https://github.com/RT-Thread/rt-thread/tree/master/bsp/raspberry-pi/raspi4-64#readme
[3] https://www.raspberrypi.com/software/
[4] https://github.com/raspberrypi/firmware/tree/master/boot
