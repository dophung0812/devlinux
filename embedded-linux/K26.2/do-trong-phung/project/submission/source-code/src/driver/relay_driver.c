// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/version.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/kref.h>
#include <linux/slab.h>
#include "../../include/gw_relay.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define GW_CLASS_CREATE(name) class_create(name)
#else
#define GW_CLASS_CREATE(name) class_create(THIS_MODULE, name)
#endif
#define RELAY_VERIFY_RETRIES 3
#define RELAY_VERIFY_DELAY_US 1000

struct relay_dev {
    struct gpio_desc *gpio[GW_RELAY_COUNT];
    struct mutex lock;
    struct mutex lifecycle_lock;
    struct kref refcount;
    struct cdev cdev;
    struct device *node;
    struct device *dev;
    bool removing;
};
static dev_t relay_devt;
static struct class *relay_class;

static void relay_dev_release(struct kref *ref)
{
    struct relay_dev *d = container_of(ref, struct relay_dev, refcount);
    kfree(d);
}

static int relay_verify_state(struct relay_dev *d, u32 id, u32 expected)
{
    int attempt, value = -EIO;

    for (attempt = 0; attempt < RELAY_VERIFY_RETRIES; attempt++) {
        value = gpiod_get_value_cansleep(d->gpio[id - 1]);
        if (value >= 0 && value == expected)
            return 0;
        if (attempt + 1 < RELAY_VERIFY_RETRIES)
            usleep_range(RELAY_VERIFY_DELAY_US, RELAY_VERIFY_DELAY_US + 500);
    }
    if (value < 0)
        dev_err(d->dev, "relay %u readback failed after %u attempts: %d\n",
                id, RELAY_VERIFY_RETRIES, value);
    else
        dev_err(d->dev,
                "relay %u readback mismatch after %u attempts: expected=%u actual=%d\n",
                id, RELAY_VERIFY_RETRIES, expected, value);
    return value < 0 ? value : -EIO;
}

static int relay_open(struct inode *inode, struct file *file)
{
    struct relay_dev *d = container_of(inode->i_cdev, struct relay_dev, cdev);
    int ret = 0;

    mutex_lock(&d->lifecycle_lock);
    if (d->removing)
        ret = -ENODEV;
    else {
        kref_get(&d->refcount);
        file->private_data = d;
    }
    mutex_unlock(&d->lifecycle_lock);
    return ret;
}

static int relay_release_file(struct inode *inode, struct file *file)
{
    struct relay_dev *d = file->private_data;
    (void)inode;
    kref_put(&d->refcount, relay_dev_release);
    return 0;
}

static long relay_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct relay_dev *d = file->private_data;
    struct relay_ioctl_data data;
    int value, ret = 0;

    if (cmd != GW_RELAY_IOC_SET && cmd != GW_RELAY_IOC_GET)
        return -ENOTTY;
    if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
        return -EFAULT;
    if (data.id < 1 || data.id > GW_RELAY_COUNT)
        return -EINVAL;

    if (mutex_lock_interruptible(&d->lock))
        return -ERESTARTSYS;
    if (READ_ONCE(d->removing)) {
        ret = -ENODEV;
        goto out;
    }
    if (cmd == GW_RELAY_IOC_SET) {
        if (data.state > GW_RELAY_ON) {
            ret = -EINVAL;
        } else {
            gpiod_set_value_cansleep(d->gpio[data.id - 1], data.state);
            ret = relay_verify_state(d, data.id, data.state);
            if (ret)
                dev_err(d->dev, "relay %u SET state=%u failed: %d\n",
                        data.id, data.state, ret);
        }
    } else {
        value = gpiod_get_value_cansleep(d->gpio[data.id - 1]);
        if (value < 0) {
            ret = value;
            dev_err(d->dev, "relay %u GET failed: %d\n", data.id, value);
        } else {
            data.state = value;
            if (copy_to_user((void __user *)arg, &data, sizeof(data)))
                ret = -EFAULT;
        }
    }
out:
    mutex_unlock(&d->lock);
    return ret;
}

static const struct file_operations relay_fops = {
    .owner = THIS_MODULE, .open = relay_open, .release = relay_release_file,
    .unlocked_ioctl = relay_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = relay_ioctl,
#endif
    .llseek = noop_llseek,
};

static int relay_probe(struct platform_device *pdev)
{
    static const char * const names[] = { "relay1", "relay2", "relay3", "relay4" };
    struct relay_dev *d;
    int i, ret;

    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (!d)
        return -ENOMEM;
    kref_init(&d->refcount);
    d->dev = &pdev->dev;
    mutex_init(&d->lock);
    mutex_init(&d->lifecycle_lock);
    for (i = 0; i < GW_RELAY_COUNT; i++) {
        d->gpio[i] = devm_gpiod_get(&pdev->dev, names[i], GPIOD_OUT_LOW);
        if (IS_ERR(d->gpio[i])) {
            ret = dev_err_probe(&pdev->dev, PTR_ERR(d->gpio[i]),
                                 "relay GPIO %d request failed\n", i + 1);
            goto fail_free;
        }
    }

    ret = alloc_chrdev_region(&relay_devt, 0, 1, GW_RELAY_DEVICE_NAME);
    if (ret)
        goto fail_free;
    relay_class = GW_CLASS_CREATE(GW_RELAY_DEVICE_NAME);
    if (IS_ERR(relay_class)) {
        ret = PTR_ERR(relay_class);
        unregister_chrdev_region(relay_devt, 1);
        goto fail_free;
    }
    cdev_init(&d->cdev, &relay_fops);
    d->cdev.owner = THIS_MODULE;
    ret = cdev_add(&d->cdev, relay_devt, 1);
    if (ret)
        goto fail_class;
    d->node = device_create(relay_class, &pdev->dev, relay_devt, d, "gw_relay");
    if (IS_ERR(d->node)) {
        ret = PTR_ERR(d->node);
        cdev_del(&d->cdev);
        goto fail_class;
    }
    platform_set_drvdata(pdev, d);
    return 0;

fail_class:
    class_destroy(relay_class);
    unregister_chrdev_region(relay_devt, 1);
fail_free:
    kref_put(&d->refcount, relay_dev_release);
    return ret;
}

static void relay_remove(struct platform_device *pdev)
{
    struct relay_dev *d = platform_get_drvdata(pdev);
    int i;

    mutex_lock(&d->lifecycle_lock);
    WRITE_ONCE(d->removing, true);
    mutex_unlock(&d->lifecycle_lock);
    device_destroy(relay_class, relay_devt);
    cdev_del(&d->cdev);
    mutex_lock(&d->lock);
    for (i = 0; i < GW_RELAY_COUNT; i++)
        gpiod_set_value_cansleep(d->gpio[i], GW_RELAY_OFF);
    mutex_unlock(&d->lock);
    class_destroy(relay_class);
    unregister_chrdev_region(relay_devt, 1);
    kref_put(&d->refcount, relay_dev_release);
}

static const struct of_device_id relay_of_match[] = {
    { .compatible = "devlinux,gw-relay" }, {}
};
MODULE_DEVICE_TABLE(of, relay_of_match);
static struct platform_driver relay_driver = {
    .probe = relay_probe, .remove = relay_remove,
    .driver = { .name = "gw_relay", .of_match_table = relay_of_match },
};
module_platform_driver(relay_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Four-channel relay character driver with readback verification");
