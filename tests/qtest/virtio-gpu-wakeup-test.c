/*
 * QTest test cases for virtio-gpu-pci S3 wakeup state preservation
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "libqos/virtio-pci.h"
#include "standard-headers/linux/pci_regs.h"
#include "standard-headers/linux/virtio_config.h"
#include "standard-headers/linux/virtio_pci.h"

#define PIIX4_PM_IO_BASE 0x600
#define PIIX4_PM_CNT_PORT (PIIX4_PM_IO_BASE + 4)
#define ACPI_S3_SLEEP_VAL ((1U << 13) | (1U << 10))

static uint8_t common_readb(QVirtioPCIDevice *vdev, uint32_t field_off)
{
    return qpci_io_readb(vdev->pdev, vdev->bar,
                         vdev->common_cfg_offset + field_off);
}

static uint16_t common_readw(QVirtioPCIDevice *vdev, uint32_t field_off)
{
    return qpci_io_readw(vdev->pdev, vdev->bar,
                         vdev->common_cfg_offset + field_off);
}

static void common_writeb(QVirtioPCIDevice *vdev, uint32_t field_off,
                          uint8_t val)
{
    qpci_io_writeb(vdev->pdev, vdev->bar,
                   vdev->common_cfg_offset + field_off, val);
}

static void common_writew(QVirtioPCIDevice *vdev, uint32_t field_off,
                          uint16_t val)
{
    qpci_io_writew(vdev->pdev, vdev->bar,
                   vdev->common_cfg_offset + field_off, val);
}

static void common_writel(QVirtioPCIDevice *vdev, uint32_t field_off,
                          uint32_t val)
{
    qpci_io_writel(vdev->pdev, vdev->bar,
                   vdev->common_cfg_offset + field_off, val);
}

static void enable_vq0(QVirtioPCIDevice *vdev)
{
    uint32_t features_lo, features_hi;

    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);

    common_writel(vdev,
                  offsetof(struct virtio_pci_common_cfg, device_feature_select),
                  0);
    features_lo = qpci_io_readl(
        vdev->pdev, vdev->bar,
        vdev->common_cfg_offset +
            offsetof(struct virtio_pci_common_cfg, device_feature));
    common_writel(vdev,
                  offsetof(struct virtio_pci_common_cfg, device_feature_select),
                  1);
    features_hi = qpci_io_readl(
        vdev->pdev, vdev->bar,
        vdev->common_cfg_offset +
            offsetof(struct virtio_pci_common_cfg, device_feature));

    common_writel(vdev,
                  offsetof(struct virtio_pci_common_cfg, guest_feature_select),
                  0);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, guest_feature),
                  features_lo);
    common_writel(vdev,
                  offsetof(struct virtio_pci_common_cfg, guest_feature_select),
                  1);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, guest_feature),
                  features_hi);

    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK);
    g_assert_true(common_readb(
                      vdev,
                      offsetof(struct virtio_pci_common_cfg, device_status)) &
                  VIRTIO_CONFIG_S_FEATURES_OK);

    common_writew(vdev, offsetof(struct virtio_pci_common_cfg, queue_select),
                  0);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, queue_desc_lo),
                  0x10000);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, queue_desc_hi),
                  0);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, queue_avail_lo),
                  0x11000);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, queue_avail_hi),
                  0);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, queue_used_lo),
                  0x12000);
    common_writel(vdev, offsetof(struct virtio_pci_common_cfg, queue_used_hi),
                  0);
    common_writew(vdev, offsetof(struct virtio_pci_common_cfg, queue_enable),
                  1);

    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

static uint16_t read_vq0_enabled(QVirtioPCIDevice *vdev)
{
    common_writew(vdev, offsetof(struct virtio_pci_common_cfg, queue_select),
                  0);
    return common_readw(vdev,
                        offsetof(struct virtio_pci_common_cfg, queue_enable));
}

static void enable_piix4_pm(QPCIBus *bus)
{
    QPCIDevice *pm = qpci_device_find(bus, QPCI_DEVFN(1, 3));
    g_assert_nonnull(pm);
    qpci_config_writel(pm, 0x40, PIIX4_PM_IO_BASE | 1);
    qpci_config_writeb(pm, 0x80, 1);
    g_free(pm);
}

static void suspend_and_wakeup(QTestState *s, QPCIBus *bus)
{
    enable_piix4_pm(bus);
    qtest_outw(s, PIIX4_PM_CNT_PORT, ACPI_S3_SLEEP_VAL);
    qtest_qmp_eventwait(s, "SUSPEND");
    qtest_qmp_assert_success(s, "{ 'execute': 'system_wakeup' }");
    qtest_qmp_eventwait(s, "WAKEUP");
}

static void restore_pci_bar(QVirtioPCIDevice *vdev, uint32_t bar_lo,
                            uint32_t bar_hi, uint16_t cmd)
{
    uint8_t bar_reg = PCI_BASE_ADDRESS_0 + vdev->bar_idx * 4;
    qpci_config_writel(vdev->pdev, bar_reg, bar_lo);
    if ((bar_lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
        PCI_BASE_ADDRESS_MEM_TYPE_64) {
        qpci_config_writel(vdev->pdev, bar_reg + 4, bar_hi);
    }
    qpci_config_writew(vdev->pdev, PCI_COMMAND, cmd);
}

static void test_virtio_gpu_s3_wakeup_preserves_state(void)
{
    QTestState *s = qtest_init("-machine pc -device virtio-gpu-pci,addr=04.0"
                               " -nodefaults");
    QPCIBus *bus = qpci_new_pc(s, NULL);
    QPCIAddress addr = { .devfn = QPCI_DEVFN(4, 0) };
    QVirtioPCIDevice *vdev = virtio_pci_new(bus, &addr);
    uint8_t bar_reg;
    uint32_t bar_lo, bar_hi = 0;
    uint16_t cmd;

    g_assert_nonnull(vdev);
    qvirtio_pci_device_enable(vdev);

    bar_reg = PCI_BASE_ADDRESS_0 + vdev->bar_idx * 4;
    bar_lo = qpci_config_readl(vdev->pdev, bar_reg);
    if ((bar_lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
        PCI_BASE_ADDRESS_MEM_TYPE_64) {
        bar_hi = qpci_config_readl(vdev->pdev, bar_reg + 4);
    }
    cmd = qpci_config_readw(vdev->pdev, PCI_COMMAND);

    /* Bring up virtio-gpu-pci with vq 0 enabled. */
    enable_vq0(vdev);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);

    /*
     * Simulate Linux virtio_pci_freeze() -> pci_disable_device(), which clears
     * PCI_COMMAND_MASTER and causes QEMU to clear VIRTIO_CONFIG_S_DRIVER_OK
     * while leaving VIRTIO_CONFIG_S_FEATURES_OK set.
     */
    qpci_config_writew(vdev->pdev, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER);
    g_assert_cmpuint(
        common_readb(vdev,
                     offsetof(struct virtio_pci_common_cfg, device_status)),
        ==,
        VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
            VIRTIO_CONFIG_S_FEATURES_OK);

    /* Enter ACPI S3 and wake up (triggers RESET_TYPE_WAKEUP). */
    suspend_and_wakeup(s, bus);
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);

    /* Virtqueue 0 must survive RESET_TYPE_WAKEUP. */
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);

    /*
     * Simulate Linux virtio_device_restore(): writes status=0, then restores
     * ACKNOWLEDGE | DRIVER | FEATURES_OK | DRIVER_OK without re-enabling vqs.
     */
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  0);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);

    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);

    /*
     * Preservation is one-shot: a subsequent guest status=0 write must perform
     * a full reset and clear virtqueue 0.
     */
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  0);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    /* A cold system_reset must always reset virtqueue 0. */
    enable_vq0(vdev);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);
    qtest_qmp_assert_success(s, "{ 'execute': 'system_reset' }");
    qtest_qmp_eventwait(s, "RESET");
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    /*
     * If the guest driver explicitly resets the device before S3 suspend (e.g.
     * a future kernel implementing virtgpu_freeze), wakeup must NOT arm
     * wakeup_preserve_pending.
     */
    enable_vq0(vdev);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  0);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);
    suspend_and_wakeup(s, bus);
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    enable_vq0(vdev);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  0);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    /*
     * A non-zero status write (e.g. VIRTIO_CONFIG_S_FAILED) while
     * wakeup_preserve_pending is armed must disarm the one-shot guard so a
     * subsequent recovery status=0 write still performs a full reset.
     */
    enable_vq0(vdev);
    qpci_config_writew(vdev->pdev, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER);
    suspend_and_wakeup(s, bus);
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_FAILED);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  0);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    /*
     * A cold system_reset while wakeup_preserve_pending is armed must disarm
     * the one-shot guard so the next guest status=0 write still resets.
     */
    enable_vq0(vdev);
    qpci_config_writew(vdev->pdev, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER);
    suspend_and_wakeup(s, bus);
    qtest_qmp_assert_success(s, "{ 'execute': 'system_reset' }");
    qtest_qmp_eventwait(s, "RESET");
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);
    enable_vq0(vdev);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  0);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    /*
     * VIRTIO_CONFIG_S_FAILED before suspend must prevent preservation on
     * wakeup.
     */
    enable_vq0(vdev);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_FAILED);
    suspend_and_wakeup(s, bus);
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    /*
     * VIRTIO_CONFIG_S_NEEDS_RESET before suspend must prevent preservation on
     * wakeup.
     */
    enable_vq0(vdev);
    common_writeb(vdev, offsetof(struct virtio_pci_common_cfg, device_status),
                  VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK |
                      VIRTIO_CONFIG_S_NEEDS_RESET);
    suspend_and_wakeup(s, bus);
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    qvirtio_pci_device_disable(vdev);
    g_free(vdev->pdev);
    g_free(vdev);
    qpci_free_pc(bus);
    qtest_quit(s);
}

static void test_non_opt_in_virtio_pci_resets_on_wakeup(void)
{
    QTestState *s = qtest_init(
        "-machine pc -device virtio-rng-pci,addr=04.0,disable-legacy=on,"
        "disable-modern=off -nodefaults");
    QPCIBus *bus = qpci_new_pc(s, NULL);
    QPCIAddress addr = { .devfn = QPCI_DEVFN(4, 0) };
    QVirtioPCIDevice *vdev = virtio_pci_new(bus, &addr);
    uint8_t bar_reg;
    uint32_t bar_lo, bar_hi = 0;
    uint16_t cmd;

    g_assert_nonnull(vdev);
    qvirtio_pci_device_enable(vdev);

    bar_reg = PCI_BASE_ADDRESS_0 + vdev->bar_idx * 4;
    bar_lo = qpci_config_readl(vdev->pdev, bar_reg);
    if ((bar_lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) ==
        PCI_BASE_ADDRESS_MEM_TYPE_64) {
        bar_hi = qpci_config_readl(vdev->pdev, bar_reg + 4);
    }
    cmd = qpci_config_readw(vdev->pdev, PCI_COMMAND);

    enable_vq0(vdev);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 1);

    /* Non-opt-in virtio-pci devices must still reset on S3 wakeup. */
    qpci_config_writew(vdev->pdev, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER);
    suspend_and_wakeup(s, bus);
    restore_pci_bar(vdev, bar_lo, bar_hi, cmd);
    g_assert_cmpuint(read_vq0_enabled(vdev), ==, 0);

    qvirtio_pci_device_disable(vdev);
    g_free(vdev->pdev);
    g_free(vdev);
    qpci_free_pc(bus);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("virtio-gpu/s3-wakeup-preserves-state",
                   test_virtio_gpu_s3_wakeup_preserves_state);
    qtest_add_func("virtio-pci/s3-wakeup-resets-non-opt-in",
                   test_non_opt_in_virtio_pci_resets_on_wakeup);

    return g_test_run();
}
