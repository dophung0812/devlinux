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
#include <linux/uaccess.h>
#include "../../include/gw_relay.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define GW_CLASS_CREATE(name) class_create(name)
#else
#define GW_CLASS_CREATE(name) class_create(THIS_MODULE, name)
#endif

struct relay_dev {
    struct gpio_desc *gpio[GW_RELAY_COUNT];
    struct mutex lock;
    struct cdev cdev;
    struct device *node;
};
static dev_t relay_devt;
static struct class *relay_class;

static int relay_open(struct inode *inode, struct file *file)
{
    file->private_data = container_of(inode->i_cdev, struct relay_dev, cdev);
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

    mutex_lock(&d->lock);
    if (cmd == GW_RELAY_IOC_SET) {
        if (data.state > GW_RELAY_ON)
            ret = -EINVAL;
        else {
            gpiod_set_value_cansleep(d->gpio[data.id - 1], data.state);
            value = gpiod_get_value_cansleep(d->gpio[data.id - 1]);
            if (value < 0)
                ret = value;
            else if (value != data.state)
                ret = -EIO;
        }
    } else {
        value = gpiod_get_value_cansleep(d->gpio[data.id - 1]);
        if (value < 0)
            ret = value;
        else {
            data.state = value;
            if (copy_to_user((void __user *)arg, &data, sizeof(data)))
                ret = -EFAULT;
        }
    }
    mutex_unlock(&d->lock);
    return ret;
}

static const struct file_operations relay_fops = {
    .owner = THIS_MODULE, .open = relay_open, .unlocked_ioctl = relay_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = relay_ioctl,
#endif
    .llseek = no_llseek,
};

static int relay_probe(struct platform_device *pdev)
{
    static const char * const names[] = {"relay1", "relay2", "relay3", "relay4"};
    struct relay_dev *d;
    int i, ret;

    d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
    if (!d) return -ENOMEM;
    mutex_init(&d->lock);
    for (i = 0; i < GW_RELAY_COUNT; i++) {
        d->gpio[i] = devm_gpiod_get(&pdev->dev, names[i], GPIOD_OUT_LOW);
        if (IS_ERR(d->gpio[i]))
            return dev_err_probe(&pdev->dev, PTR_ERR(d->gpio[i]),
                                 "relay GPIO request failed\n");
    }

    ret = alloc_chrdev_region(&relay_devt, 0, 1, GW_RELAY_DEVICE_NAME);
    if (ret) return ret;
    relay_class = GW_CLASS_CREATE(GW_RELAY_DEVICE_NAME);
    if (IS_ERR(relay_class)) {
        ret = PTR_ERR(relay_class);
        unregister_chrdev_region(relay_devt, 1);
        return ret;
    }
    cdev_init(&d->cdev, &relay_fops);
    d->cdev.owner = THIS_MODULE;
    ret = cdev_add(&d->cdev, relay_devt, 1);
    if (ret) goto fail;
    d->node = device_create(relay_class, &pdev->dev, relay_devt, d, "gw_relay");
    if (IS_ERR(d->node)) {
        ret = PTR_ERR(d->node);
        cdev_del(&d->cdev);
        goto fail;
    }
    platform_set_drvdata(pdev, d);
    return 0;
fail:
    class_destroy(relay_class);
    unregister_chrdev_region(relay_devt, 1);
    return ret;
}

static void relay_remove(struct platform_device *pdev)
{
    struct relay_dev *d = platform_get_drvdata(pdev);
    int i;
    for (i = 0; i < GW_RELAY_COUNT; i++)
        gpiod_set_value_cansleep(d->gpio[i], 0);
    device_destroy(relay_class, relay_devt);
    cdev_del(&d->cdev);
    class_destroy(relay_class);
    unregister_chrdev_region(relay_devt, 1);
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
MODULE_DESCRIPTION("Four-channel relay character driver");
