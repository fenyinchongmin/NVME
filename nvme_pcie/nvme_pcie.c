#include <linux/init.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>
#include <linux/nvme.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/sizes.h>
#include <linux/iopoll.h>

/*
 * 当前阶段：读取 BAR0 寄存器，并申请、初始化、释放 Admin SQ/CQ 内存。
 * 尚未写入 AQA/ASQ/ACQ 或设置 CC.EN，SSD 还不知道这些新队列的地址。
 */

/* 深度的单位是条目：SQ、CQ 各 16 条，不代表同时提交 16 条命令。 */
#define LAB_ADMIN_DEPTH 16

/* SQ、CQ 各申请 4 KB；多出的空间不计入队列深度。 */
#define LAB_QUEUE_MEM_SIZE SZ_4K

struct lab_nvme_dev;

/* PCI 核心用这张表判断驱动是否支持某个设备。 */
static const struct pci_device_id lab_nvme_ids[] = {
    { PCI_DEVICE(0x144d, 0xa802) },
    { 0, }
};
MODULE_DEVICE_TABLE(pci, lab_nvme_ids);

struct lab_nvme_queue {
    struct nvme_command *sq_cmds;  /* SQ 的 CPU 虚拟地址，用来填写命令。 */
    struct nvme_completion *cqes; /* CQ 的 CPU 虚拟地址，用来读取完成记录。 */

    dma_addr_t sq_dma_addr; /* 设备使用的 SQ 地址，后续写入 ASQ。 */
    dma_addr_t cq_dma_addr; /* 设备使用的 CQ 地址，后续写入 ACQ。 */

    u32 depth;             /* 有效条目数，不是申请的内存字节数。 */
    u16 sq_tail;
    u16 cq_head;
    u8 cq_phase;
    u16 qid;               /* Admin Queue 的 QID 固定为 0。 */

    struct lab_nvme_dev *dev; /* 指回所属设备，不额外分配或增加引用。 */
};

struct lab_nvme_dev {
    struct lab_nvme_queue *queues; /* 当前只申请一个软件队列结构。 */
    struct device *dev;           /* 借用 &pdev->dev，不需要 put_device()。 */
    u32 __iomem *dbs;
    unsigned long bar_mapped_size;
    void __iomem *bar;
    u64 cap; /* 读取 NVME_REG_CAP，供启用/禁用控制器时使用。 */
    struct nvme_id_ctrl *id_ctrl;
    dma_addr_t id_dma;
};

/*
 * 与 dma_alloc_coherent() 使用相同的设备、大小、CPU 地址和 DMA 地址。
 * 当前队列尚未交给 SSD，可直接释放；以后启用控制器后，须先停止其
 * 对队列的访问，确认安全后才能调用本函数，不能仅凭命令超时就释放。
 */
static void lab_nvme_free_queue(struct lab_nvme_dev *dev,
                               struct lab_nvme_queue *nvmeq)
{
    /* 反向释放：CQ 后申请，先释放；用 CPU 指针判断是否申请成功。 */
    if (nvmeq->cqes) {
        dma_free_coherent(dev->dev, LAB_QUEUE_MEM_SIZE,
                          nvmeq->cqes, nvmeq->cq_dma_addr);
        nvmeq->cqes = NULL;
        nvmeq->cq_dma_addr = 0;
    }

    if (nvmeq->sq_cmds) {
        dma_free_coherent(dev->dev, LAB_QUEUE_MEM_SIZE,
                          nvmeq->sq_cmds, nvmeq->sq_dma_addr);
        nvmeq->sq_cmds = NULL;
        nvmeq->sq_dma_addr = 0;
    }
}

/*
 * 对 kzalloc() 得到的软件队列调用一次，只负责申请和初始化 DMA 内存。
 * 成功后由调用者负责释放；失败时本函数回收内部已申请的 DMA 内存。
 */
static int lab_nvme_alloc_queue(struct lab_nvme_dev *dev,
                               struct lab_nvme_queue *nvmeq)
{
    int ret;

    nvmeq->dev = dev;
    nvmeq->depth = LAB_ADMIN_DEPTH;
    nvmeq->qid = 0;

    /* 防止以后改大深度，却忘记同步调整每个缓冲区的申请大小。 */
    /*这里不理解，需要研究一下*/
    if (nvmeq->depth * sizeof(*nvmeq->sq_cmds) > LAB_QUEUE_MEM_SIZE ||
        nvmeq->depth * sizeof(*nvmeq->cqes) > LAB_QUEUE_MEM_SIZE) {
        dev_err(dev->dev, "Admin queue depth exceeds DMA buffer capacity\n");
        return -EINVAL;
    }

    /* 返回 CPU 虚拟地址，并通过输出参数取得设备可用的 DMA 地址。 */
    nvmeq->sq_cmds = dma_alloc_coherent(dev->dev, LAB_QUEUE_MEM_SIZE,
                                       &nvmeq->sq_dma_addr, GFP_KERNEL);
    if (!nvmeq->sq_cmds)
        return -ENOMEM;

    nvmeq->cqes = dma_alloc_coherent(dev->dev, LAB_QUEUE_MEM_SIZE,
                                    &nvmeq->cq_dma_addr, GFP_KERNEL);
    if (!nvmeq->cqes) {
        ret = -ENOMEM;
        goto err_free;
    }
    /*
     * 为后续采用 4 KB 控制器页配置检查队列基址的对齐。
     * 真正设置 CC.MPS 前，还必须检查 CAP 是否支持 4 KB 控制器页。
     * DMA API 已提供页级对齐，这里保留检查便于学习和定位问题。
     */
    if (((u64)nvmeq->sq_dma_addr & (SZ_4K - 1)) ||
        ((u64)nvmeq->cq_dma_addr & (SZ_4K - 1))) {
        ret = -EINVAL;
        goto err_free;
    }


    /* 清零 SQ 的整块主机 DMA 内存，使命令槽位和保留字段初始为 0。 */
    memset(nvmeq->sq_cmds, 0, LAB_QUEUE_MEM_SIZE);
    /*
    * 清零 CQ 的整块主机 DMA 内存。
    * 所有完成记录的 status 都为 0，其中 Phase Tag 也为 0。
    * 这样cq中的所有cqe的Tag Phase都为0,Tag Phase在status的bit0中,软件最初期待Phase=1,因此不会把空条目误认为新完成。
    */
    memset(nvmeq->cqes, 0, LAB_QUEUE_MEM_SIZE);
    /* 软件从 SQ 的第 0 个位置开始提交命令。 */
    nvmeq->sq_tail = 0;
    /* 软件从 CQ 的第 0 个位置开始检查完成记录。 */
    nvmeq->cq_head = 0;
    /*
    * 软件最初期待 Phase=1。
    * 此时 CQ 中的 Phase 全为 0，因此不会把空条目误认为新完成。
    */
    nvmeq->cq_phase = 1;

    dev_info(dev->dev,
             "[S4] Admin memory ready: qid=%u depth=%u, "
             "SQ DMA=%pad CQ DMA=%pad\n",
             nvmeq->qid, nvmeq->depth,
             &nvmeq->sq_dma_addr, &nvmeq->cq_dma_addr);

    return 0;

err_free:
    lab_nvme_free_queue(dev, nvmeq);
    return ret;
}

/*
 * 准备 PCI 内存访问和 DMA 地址能力，不设置 NVMe 的 CC.EN。
 * 当前仅申请 DMA 内存，尚不启动 SSD DMA，因此暂不调用 pci_set_master()。
 * 若 DMA 能力设置失败，在这里撤销已成功的 PCI 使能。
 * lab_nvme_pci_enable()全是ai写的，需要理解
 */
static int lab_nvme_pci_enable(struct lab_nvme_dev *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev->dev);
    int ret;

    ret = pci_enable_device_mem(pdev);
    if (ret) {
        dev_err(dev->dev, "[S1] PCI enable failed: %d\n", ret);
        return ret;
    }

    ret = dma_set_mask_and_coherent(dev->dev, DMA_BIT_MASK(64));
    if (ret) {
        dev_err(dev->dev, "[S1] DMA mask setup failed: %d\n", ret);
        pci_disable_device(pdev);
        return ret;
    }

    return 0;
}

/* 申请 BAR0 并建立映射；失败时回收本函数内部取得的 BAR0 使用权。 */
static int lab_nvme_dev_map(struct lab_nvme_dev *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev->dev);
    unsigned long map_size = NVME_REG_DBS + SZ_4K;
    int ret;

    /* 1. 确认 BAR0 是内存资源，可以通过 MMIO 访问。 */
    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM))
        return -ENODEV;
    /* 2. 确认 BAR0 的实际长度足够，避免访问越界。 */
    if (pci_resource_len(pdev, 0) < map_size)
        return -ENODEV;

    /* 3. 申请 BAR0 地址区间的使用权。 */
    ret = pci_request_region(pdev, 0, "lab_nvme");
    if (ret)
        return ret;
    /* 4. 将 BAR0 前 8 KB 映射到内核虚拟地址空间。 */
    dev->bar = pci_iomap(pdev, 0, map_size);
    if (!dev->bar) {
        /* 映射失败，归还刚才申请的 BAR0。 */
        pci_release_region(pdev, 0);
        return -ENOMEM;
    }

    /* 5. 记录实际映射长度和 Doorbell 基址，当前还不会写 Doorbell。 */
    dev->bar_mapped_size = map_size;
    dev->dbs = dev->bar + NVME_REG_DBS;

    return 0;
}


static int lab_nvme_disable_ctrl(struct lab_nvme_dev *dev)
{
    u32 cc, csts;
    unsigned long timeout_us;
    int ret;

    cc = readl(dev->bar + NVME_REG_CC);
    csts = readl(dev->bar + NVME_REG_CSTS);

    if (dev->cap == ~0ULL || cc == ~0U || csts == ~0U)
        return -ENODEV;

    dev_info(dev->dev,
             "[CTRL] before disable: CC=%#x CSTS=%#x\n",
             cc, csts);

    /* 2. 清除使能位和旧的关闭通知，保留其他配置位。 */
    cc &= ~(NVME_CC_ENABLE | NVME_CC_SHN_MASK);
    writel(cc, dev->bar + NVME_REG_CC);

    /* 3. 沿用 Linux 5.10 的超时计算方式，单位为微秒。 */
    timeout_us = (NVME_CAP_TIMEOUT(dev->cap) + 1) * 500000U;

     /* 4. 等待 RDY 清零；设备失联时也立即结束等待。 */
    ret = readl_poll_timeout(dev->bar + NVME_REG_CSTS, csts,
                            csts == ~0U ||
                            !(csts & NVME_CSTS_RDY),
                            1000, timeout_us);
    if (csts == ~0U)
        return -ENODEV;

    if (ret) {
        dev_err(dev->dev,
                "[CTRL] disable timed out: CSTS=%#x\n", csts);
        return ret;
    }

    /* 5. 再读一次 CC，确认 EN 的实际读回值。 */
    cc = readl(dev->bar + NVME_REG_CC);
    if (cc == ~0U)
        return -ENODEV;

    if (cc & NVME_CC_ENABLE)
        return -EIO;

    dev_info(dev->dev,
             "[CTRL] disabled: CC=%#x CSTS=%#x (EN=0 RDY=0)\n",
             cc, csts);
    return 0;
}


/*
 * 调用前提：
 * 1. PCI 已使能，BAR0 已映射。
 * 2. 控制器已经禁用：EN=0、RDY=0。
 * 3. SQ/CQ 已初始化，AQA/ASQ/ACQ 已配置成功。
 *
 * 注意：返回失败时，可能已经写过 CC.EN=1。
 * 调用者必须先确认控制器停止，再释放队列 DMA 内存。
 */
static int lab_nvme_enable_ctrl(struct lab_nvme_dev *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev->dev);
    u32 cc, csts;
    unsigned long timeout_us;
    int ret;
    
    cc = readl(dev->bar + NVME_REG_CC);
    csts = readl(dev->bar + NVME_REG_CSTS);

    if (dev->cap == ~0ULL || cc == ~0U || csts == ~0U)
        return -ENODEV;
    /* 必须在控制器已经停止的状态下配置并重新启用。 */
    if ((cc & NVME_CC_ENABLE) || (csts & NVME_CSTS_RDY))
        return -EBUSY;
    /* 1. 确认控制器支持 NVM 命令集。 */
    if (!(NVME_CAP_CSS(dev->cap) & NVME_CAP_CSS_NVM))
        return -EOPNOTSUPP;
    /* MPSMIN=0 表示控制器允许使用最小的 4 KB 页。 */
    if (NVME_CAP_MPSMIN(dev->cap) != 0)
        return -EOPNOTSUPP;

    dev_info(dev->dev,
             "[CTRL] before enable: CC=%#x CSTS=%#x\n",
             cc, csts);
    
      /*
     * 本阶段采用轮询，未启用 MSI-X。
     * 屏蔽控制器的 INTx/MSI 中断，暂不注册中断处理函数。这里不理解
     */
    writel(~0U, dev->bar + NVME_REG_INTMS);

    /* 允许 PCI 设备主动访问主机内存，但这一步本身不提交命令。 */
    pci_set_master(pdev);

    /*
     * 使用标准 NVM 配置：
     * MPS=0：4 KB 控制器页。
     * IOSQES=6：后续 I/O SQ 条目为 2^6=64 字节。
     * IOCQES=4：后续 I/O CQ 条目为 2^4=16 字节。
     */
    cc = NVME_CC_CSS_NVM |
     (0U << NVME_CC_MPS_SHIFT) |
     NVME_CC_AMS_RR |
     NVME_CC_SHN_NONE |
     NVME_CC_IOSQES |
     NVME_CC_IOCQES |
     NVME_CC_ENABLE;


    dma_wmb(); /* 保证之前对队列内存的初始化先于控制器启动。 */


    writel(cc, dev->bar + NVME_REG_CC);
    
    /* 3. 沿用 Linux 5.10 的超时计算方式，单位为微秒。 */
    timeout_us = (NVME_CAP_TIMEOUT(dev->cap) + 1) * 500000U;

     /* 4. 等待 RDY 置位；设备失联时也立即结束等待。 */
    ret = readl_poll_timeout(dev->bar + NVME_REG_CSTS, csts,
                            csts == ~0U ||
                            (csts & NVME_CSTS_CFS) ||
                            (csts & NVME_CSTS_RDY),
                            1000, timeout_us);
    if (csts == ~0U)
        return -ENODEV;
    
    if (csts & NVME_CSTS_CFS) {
        dev_err(dev->dev,
                "[CTRL] fatal error: CSTS=%#x\n", csts);
        return -EIO;
    }   

    if (ret) {
        dev_err(dev->dev,
                "[CTRL] enable timed out: CSTS=%#x\n", csts);
        return ret;
    }

    /* 5. 再读一次 CC，确认 EN 的实际读回值。 */
    cc = readl(dev->bar + NVME_REG_CC);
    if (cc == ~0U)
        return -ENODEV;

    if (!(cc & NVME_CC_ENABLE))
        return -EIO;

    dev_info(dev->dev,
             "[CTRL] enabled: CC=%#x CSTS=%#x (EN=1 RDY=1)\n",
             cc, csts);

    return 0;
}


static int lab_nvme_setup_admin_regs(struct lab_nvme_dev *dev,
                                     struct lab_nvme_queue *nvmeq)
{
    u32 cc, csts;
    u32 aqa, aqa_read;
    u64 asq_read, acq_read;

    /* 1. 必须是已分配内存的 Admin 队列。 */
    if (nvmeq->qid != 0 || !nvmeq->sq_cmds || !nvmeq->cqes)
        return -EINVAL;

    /* AQA 的两个深度字段均为 12 位，实际深度范围是 2～4096。 */
    if (nvmeq->depth < 2 || nvmeq->depth > 4096)
        return -EINVAL;

    /* 2. 确认控制器已经完成禁用。 */
    cc = readl(dev->bar + NVME_REG_CC);
    csts = readl(dev->bar + NVME_REG_CSTS);
    if(cc == ~0U || csts == ~0U)
        return -ENODEV;
    if(cc & NVME_CC_ENABLE || csts & NVME_CSTS_RDY)
    {
        dev_info(dev->dev,
             "[AQ] controller not disabled: CC=%#x CSTS=%#x\n",
             cc, csts);
        return -EBUSY;
    }

    /* 3. 低 12 位为 ASQS，bits 27:16 为 ACQS。AQA是配置sq与cq大小的寄存器 */
    aqa = ((nvmeq->depth - 1)) |
          ((nvmeq->depth - 1) << 16);

    /* 4. 写入队列深度及完整的 64 位 DMA 地址。 */
    writel(aqa, dev->bar + NVME_REG_AQA);
    lo_hi_writeq(nvmeq->sq_dma_addr, dev->bar + NVME_REG_ASQ);
    lo_hi_writeq(nvmeq->cq_dma_addr, dev->bar + NVME_REG_ACQ);

    /* 5. 读回硬件寄存器，检查实际保存的内容。 */
    aqa_read = readl(dev->bar + NVME_REG_AQA);
    asq_read = lo_hi_readq(dev->bar + NVME_REG_ASQ);
    acq_read = lo_hi_readq(dev->bar + NVME_REG_ACQ);

    if(aqa_read != aqa || asq_read != (u64)nvmeq->sq_dma_addr || acq_read != (u64)nvmeq->cq_dma_addr)
    {
        dev_err(dev->dev,
                "[AQ] readback mismatch: AQA=%#x ASQ=%#llx ACQ=%#llx\n",
                aqa_read, (unsigned long long)asq_read, (unsigned long long)acq_read);
        return -EIO;
    }
    
    dev_info(dev->dev,
             "[AQ] registers verified: AQA=%#x ASQ=%#llx ACQ=%#llx\n",
             aqa_read,
            (unsigned long long)asq_read,
            (unsigned long long)acq_read);

    return 0;
}                                     
static int lab_nvme_wait_admin_cqe(struct lab_nvme_dev *dev,
                                   u16 expected_cid)
{
    struct lab_nvme_queue *q = &dev->queues[0];
    struct nvme_completion *cqe = &q->cqes[q->cq_head];

    /* stride 的单位是 u32，不是字节。 */
    u32 stride = 1U << NVME_CAP_STRIDE(dev->cap);
    u32 __iomem *cq_db =
        dev->dbs + (2 * q->qid + 1) * stride;

    __le16 raw_status;
    u16 status, cid, sqid;
    u16 sc, sct;
    int ret;

    /*
     * CQ 位于主机 DMA 内存，所以使用 READ_ONCE，
     * 不使用读取 MMIO 寄存器的 readl()。
     *
     * status 的 bit 0 是 Phase Tag。
     * 与软件期待的 cq_phase 相等，才表示这是新的完成记录。
     *
     * 约每 1 ms 检查一次，本例最多等待 5 秒。
     */
    ret = read_poll_timeout(READ_ONCE, raw_status,
                           (le16_to_cpu(raw_status) & 1) ==
                               q->cq_phase,
                           1000, 5000000U, false,
                           cqe->status);
    if (ret) {
        dev_err(dev->dev,
                "[ID] completion timeout: head=%u phase=%u status=%#x\n",
                q->cq_head, q->cq_phase,
                le16_to_cpu(raw_status));
        return ret;
    }

    /*
     * 已观察到有效 Phase。
     * 保证后面对 CQE 其他字段、Identify 数据的读取，
     * 排在这次有效性判断之后。
     */
    dma_rmb();

    cid = READ_ONCE(cqe->command_id);
    sqid = le16_to_cpu(READ_ONCE(cqe->sq_id));
    status = le16_to_cpu(raw_status);

    /* 确认完成记录对应我们提交的命令。 */
    if (cid != expected_cid || sqid != q->qid) {
        dev_err(dev->dev,
                "[ID] unexpected completion: cid=%u sqid=%u\n",
                cid, sqid);
        return -EIO;
    }

    /* status 的 bits 8:1 为 SC，bits 11:9 为 SCT。 */
    sc = (status >> 1) & 0xff;
    sct = (status >> 9) & 0x7;

    /*
     * 当前 CQE 已读取完，推进软件头指针。
     * 绕回第 0 项时，切换下一轮期待的 Phase。
     */
    q->cq_head++;
    if (q->cq_head == q->depth) {
        q->cq_head = 0;
        q->cq_phase ^= 1;
    }

    /* 通知 SSD：这个完成槽位已经消费，可以重新使用。 */
    writel(q->cq_head, cq_db);

    /*
     * 即使命令执行失败，这条完成记录也已经消费，
     * 所以上面的 CQ head 更新仍然需要执行。
     */
    if (sc || sct) {
        dev_err(dev->dev,
                "[ID] command failed: SCT=%u SC=%u status=%#x\n",
                sct, sc, status);
        return -EIO;
    }

    dev_info(dev->dev,
             "[ID] Identify Controller completed: cid=%u status=%#x\n",
             cid, status);
    return 0;
}
static int lab_nvme_prepare_identify(struct lab_nvme_dev *dev)
{
    /* 清零整条命令，包括暂时不用的字段和保留字段。 */
    struct nvme_command cmd = { 0 };
    struct lab_nvme_queue *q = &dev->queues[0];
    u32 stride = 1U << NVME_CAP_STRIDE(dev->cap);
    u32 __iomem *sq_db = dev->dbs + (2 * q->qid) * stride;

    /* CPU 通过 id 访问缓冲区；SSD 通过 id_dma 访问同一块内存。 */
    struct nvme_id_ctrl *id;
    dma_addr_t id_dma;
    /* 当前只执行一次 Identify，避免覆盖尚未释放的缓冲区。 */
    if (dev->id_ctrl)
        return -EBUSY;

    /* 当前只有 QID=0，确保 Admin CQ Doorbell 完整落在映射内。 */
    if (NVME_REG_DBS + (stride + 1UL) * sizeof(u32) >
    dev->bar_mapped_size) {
    dev_err(dev->dev, "[ID] CQ doorbell exceeds BAR mapping\n");
    return -ENOSPC;
    }

    /* 单独申请 4 KB，用于接收 Identify Controller 返回的数据。 */
    id = dma_alloc_coherent(dev->dev, NVME_IDENTIFY_DATA_SIZE,
                            &id_dma, GFP_KERNEL);
    if (!id)
        return -ENOMEM;
    dev->id_ctrl = id;  
    dev->id_dma = id_dma;


    /* 清零只是建立初始状态，此时里面还没有 SSD 返回的信息。 */
    memset(id, 0, NVME_IDENTIFY_DATA_SIZE);

    /* Opcode = 0x06：执行 Identify 命令。 */
    cmd.identify.opcode = nvme_admin_identify;

    /*
     * 命令标识符 CID。
     * 初期一次只提交一条命令，先使用 0；
     * 后面通过 CQE 中的 command_id 匹配这条命令。
     */
    cmd.identify.command_id = 0;

    /* CNS = 1：查询 Controller 信息。 */
    cmd.identify.cns = NVME_ID_CNS_CTRL;

    /* 查询 Controller，不指定某个 Namespace。 */
    cmd.identify.nsid = cpu_to_le32(0);

    /*
     * PRP1 保存数据缓冲区的 DMA 地址，不能填写 CPU 指针 id。
     * NVMe 多字节数值字段使用小端格式。
     */
    cmd.identify.dptr.prp1 = cpu_to_le64((u64)id_dma);

    /*
     * 当前控制器页为 4 KB，缓冲区为 4 KB 且满足页对齐，
     * 数据在一页内，PRP1 已足够，PRP2 保持为 0。
     * flags 也保持为 0，选择默认的 PRP 数据指针格式。
     */

    dev_info(dev->dev,
             "[ID] prepared: opcode=%#x cns=%u cid=%u data_dma=%pad\n",
             cmd.identify.opcode, cmd.identify.cns,
             cmd.identify.command_id, &id_dma);
        
    /*
     * 后续在这里增加：
     * 1. 将 cmd 复制到 SQ 并敲 Doorbell。
     * 2. 等待并检查 CQE。
     * 3. 成功后读取 id 中的数据。
     */
    memcpy(&q->sq_cmds[q->sq_tail], &cmd, sizeof(cmd));
    q->sq_tail++;
    if(q->sq_tail >= q->depth)
        q->sq_tail = 0;
    /* 3. 敲 SQ Tail Doorbell，通知 SSD */
    writel(q->sq_tail, sq_db);
    
    
    /*
     * 本阶段没有将命令交给设备，缓冲区可以直接释放。
     * 后续一旦提交，就必须保留到命令完成或设备可靠停止。
     */
    /*dma_free_coherent(dev->dev, NVME_IDENTIFY_DATA_SIZE,
                      id, id_dma);*/

    return lab_nvme_wait_admin_cqe(dev, cmd.identify.command_id);
}

/*
 * 调用前确认设备已经停止访问该缓冲区。
 * 尚未分配时，允许直接调用。
 */
static void lab_nvme_free_identify(struct lab_nvme_dev *dev)
{
    if (!dev->id_ctrl)
        return;

    dma_free_coherent(dev->dev, NVME_IDENTIFY_DATA_SIZE,
                      dev->id_ctrl, dev->id_dma);

    dev->id_ctrl = NULL;
    dev->id_dma = 0;
}

static void lab_nvme_print_ctrl_info(struct lab_nvme_dev *dev)
{
    const struct nvme_id_ctrl *id = dev->id_ctrl;

    /* 多字节数值字段按 NVMe 的小端格式保存。 */
    dev_info(dev->dev, "[ID] VID=%#06x SSVID=%#06x\n",
             le16_to_cpu(id->vid),
             le16_to_cpu(id->ssvid));

    /*
     * 这些字段是固定长度的 ASCII 字符数组。
     * 使用精度限制打印长度，不依赖末尾有 '\0'。
     */
    dev_info(dev->dev, "[ID] Model: %.*s\n",
             40, id->mn);

    dev_info(dev->dev, "[ID] Serial: %.*s\n",
             20, id->sn);

    dev_info(dev->dev, "[ID] Firmware: %.*s\n",
             8, id->fr);
}

/* 先定义回调，再在下面的 pci_driver 中引用它们。 */
static int lab_nvme_probe(struct pci_dev *pdev,
                          const struct pci_device_id *id)
{
    int ret;
    int stop_ret;
    struct lab_nvme_dev *dev;
    u32 vs, csts;

    dev_info(&pdev->dev, "[S0] probe: vendor=%04x device=%04x\n",
             pdev->vendor, pdev->device);

    /* 1. 分配驱动私有状态。 */
    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;
    dev->dev = &pdev->dev;

    /* 2. PCI/DMA 准备失败时，辅助函数已自行回滚 PCI 使能。 */
    ret = lab_nvme_pci_enable(dev);
    if (ret)
        goto err_free;
    dev_info(&pdev->dev, "[S1] PCI memory and DMA mask ready\n");

    /* 3. 申请 BAR0 并建立映射。 */
    /* 映射失败：还需要撤销已经成功的 PCI 使能。 */
    ret = lab_nvme_dev_map(dev);
    if (ret) {
        dev_err(&pdev->dev, "[S2] BAR0 map failed: %d\n", ret);
        goto err_disable;
    }
    dev_info(&pdev->dev, "[S2] BAR0 mapped: %lu bytes\n",
             dev->bar_mapped_size);

    /* 4. 读取寄存器；当前不设置 CC.EN，CSTS.RDY=0 本身不代表失败。 */
    csts = readl(dev->bar + NVME_REG_CSTS);
    if (csts == 0xffffffffU) {
        dev_err(&pdev->dev, "[S3] NVMe controller not responding\n");
        ret = -ENODEV;
        goto err_unmap;
    }
    
    if (ret) {
        dev_err(&pdev->dev, "[S3] NVMe controller disable failed: %d\n", ret);
        goto err_unmap;
    }

    dev->cap = lo_hi_readq(dev->bar + NVME_REG_CAP);
    vs = readl(dev->bar + NVME_REG_VS);
    /* 先打印禁用前的寄存器状态。 */
    dev_info(&pdev->dev, "[S3] CAP=%#llx VS=%#x CSTS=%#x\n",
             (unsigned long long)dev->cap, vs, csts);

    /* 调用之后，立即检查本次调用的返回值。 */
    ret = lab_nvme_disable_ctrl(dev);
    if (ret) {
        dev_err(&pdev->dev,
            "[CTRL] disable failed: %d\n", ret);
        goto err_unmap;
    }

    /* 5. 分配一个软件队列结构；其中的 DMA 指针初始为 NULL。 */ 
    dev->queues = kzalloc(sizeof(*dev->queues), GFP_KERNEL);
    if (!dev->queues) {
        ret = -ENOMEM;
        goto err_unmap;
    }
    /* 6. 必须保存本次调用的返回值，不能检查前一次 map 留下的 ret。 */
    ret = lab_nvme_alloc_queue(dev, &dev->queues[0]);
    if (ret) {
        dev_err(&pdev->dev, "[S4] Admin memory allocation failed: %d\n", ret);
        goto err_free_queues;
    }
    /* 新增：将已分配的队列内存配置到控制器寄存器 */
    ret = lab_nvme_setup_admin_regs(dev, &dev->queues[0]);
    if (ret) {
        dev_err(&pdev->dev, "[AQ] register setup failed: %d\n", ret);
        goto err_free_queue_dma;
    }

    ret = lab_nvme_enable_ctrl(dev);
    if (ret) {
        dev_err(&pdev->dev, "[CTRL] enable failed: %d\n", ret);
        goto err_stop_ctrl;
    }
    
    ret = lab_nvme_prepare_identify(dev);
    if (ret) {
        dev_err(&pdev->dev, "[ID] prepare failed: %d\n", ret);
        goto err_stop_ctrl;
    }

    lab_nvme_print_ctrl_info(dev);
    /* 保存到 pdev->dev.driver_data，供 remove() 取回，不改变 device 指针。 */
    lab_nvme_free_identify(dev);

    pci_set_drvdata(pdev, dev);
    /* 当前成功只表示寄存器可读、队列内存已准备好，还不能提交命令。 */
    return 0;
err_stop_ctrl:
     /*
     * 启用函数返回失败时，可能已经写过 CC.EN=1。
     * 必须确认控制器停止，再释放它可能访问的 DMA 内存。
     */
    stop_ret = lab_nvme_disable_ctrl(dev);
    /*
     * 关闭 Bus Master，禁止设备继续主动发起 DMA。
     * 这一步本身不能证明之前的 DMA 已全部结束。
     */
    pci_clear_master(pdev);
    if (stop_ret){
        /*
         * 学习阶段的保守处理：
         * 无法确认停止，保留 SQ/CQ DMA 内存到重启，
         * 避免它们被重新分配后仍遭到设备访问。
         */
        dev_err(&pdev->dev,
                "[CTRL] stop failed: %d; "
                "retaining SQ/CQ DMA until reboot\n", 
                stop_ret);
            /* 跳过 DMA 释放，继续清理软件结构等其他资源。 */
        goto err_free_queues;
    }
err_free_queue_dma:
    lab_nvme_free_queue(dev, &dev->queues[0]);
    lab_nvme_free_identify(dev);
err_free_queues:
    /* 分配函数失败时已回收 DMA，这里只释放软件结构，而且只释放一次。 */
    kfree(dev->queues);
err_unmap:
    pci_iounmap(pdev, dev->bar);
    pci_release_region(pdev, 0);
err_disable:
    pci_disable_device(pdev);
err_free:
    kfree(dev);
    return ret;
}

static void lab_nvme_remove(struct pci_dev *pdev)
{
    struct lab_nvme_dev *dev = pci_get_drvdata(pdev);
    int stop_ret;

    if (!dev)
        return;

    pci_set_drvdata(pdev, NULL);
    /* BAR 映射仍然有效时，先操作寄存器停止控制器。 */
    stop_ret = lab_nvme_disable_ctrl(dev);

    /* 禁止设备继续主动发起 DMA。 */
    pci_clear_master(pdev);
    if (!stop_ret) {
        /* 已确认停止，可以归还队列 DMA 内存。 */
        lab_nvme_free_identify(dev);
        lab_nvme_free_queue(dev, &dev->queues[0]);
    } else {
        /*
         * 无法确认停止，保留 DMA 内存；
         * 此异常情况下不能声称所有资源都已释放。
         */
        dev_err(&pdev->dev,
                "[CTRL] stop failed during remove: %d; "
                "retaining SQ/CQ DMA until reboot\n",
                stop_ret);
    }
    /* 当前新队列尚未交给 SSD，按申请的逆序完整回收。 */
    /* lab_nvme_free_queue(dev, &dev->queues[0]); */
    kfree(dev->queues);
    pci_iounmap(pdev, dev->bar);
    pci_release_region(pdev, 0);
    pci_disable_device(pdev);
    kfree(dev);

    dev_info(&pdev->dev, "[S5] driver removed, all resources released\n");
}

static struct pci_driver lab_nvme_driver = {
    .name     = "lab_nvme",
    .id_table = lab_nvme_ids,
    .probe    = lab_nvme_probe,
    .remove   = lab_nvme_remove,
};

/* 自动生成模块入口和出口，注册与注销上面的 PCI 驱动。 */
module_pci_driver(lab_nvme_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Learning NVMe PCI registers and Admin queue DMA allocation");
