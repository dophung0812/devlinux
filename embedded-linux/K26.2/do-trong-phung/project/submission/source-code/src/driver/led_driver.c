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
#include <linux/workqueue.h>
#include <linux/uaccess.h>
#include "../../include/gw_led.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define GW_CLASS_CREATE(name) class_create(name)
#else
#define GW_CLASS_CREATE(name) class_create(THIS_MODULE, name)
#endif

struct led_dev {
    struct gpio_desc *gpio;
    struct delayed_work work;
    struct mutex lock;
    enum gw_led_mode mode;
    bool on;
    struct cdev cdev;
    struct device *node;
};
static dev_t led_devt;
static struct class *led_class;

static void led_work(struct work_struct *work)
{
    struct led_dev *d = container_of(to_delayed_work(work), struct led_dev, work);
    mutex_lock(&d->lock);
    if (d->mode == LED_BLINK) {
        d->on = !d->on;
        gpiod_set_value_cansleep(d->gpio, d->on);
        schedule_delayed_work(&d->work, msecs_to_jiffies(250));
    }
    mutex_unlock(&d->lock);
}

static int led_open(struct inode *inode, struct file *file)
{
    file->private_data = container_of(inode->i_cdev, struct led_dev, cdev);
    return 0;
}

static ssize_t led_write(struct file *file, const char __user *buf,
                         size_t count, loff_t *ppos)
{
    struct led_dev *d = file->private_data;
    char text[8] = {0};
    unsigned long mode;
    int ret;

    if (!count || count >= sizeof(text))
        return -EINVAL;
    if (copy_from_user(text, buf, count))
        return -EFAULT;
    ret = kstrtoul(strim(text), 10, &mode);
    if (ret || mode > LED_BLINK)
        return -EINVAL;

    cancel_delayed_work_sync(&d->work);
    mutex_lock(&d->lock);
    d->mode = mode;
    d->on = (mode == LED_ON);
    gpiod_set_value_cansleep(d->gpio, d->on);
    if (mode == LED_BLINK)
        schedule_delayed_work(&d->work, msecs_to_jiffies(250));
    mutex_unlock(&d->lock);
    return count;
}

static const struct file_operations led_fops = {
    .owner = THIS_MODULE, .open = led_open, .write = led_write,
    .llseek = no_llseek,
};

static int led_probe(struct platform_device *pdev)
{
    struct led_dev *d;
    int ret;
    d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
    if (!d) return -ENOMEM;
    d->gpio = devm_gpiod_get(&pdev->dev, "led", GPIOD_OUT_LOW);
    if (IS_ERR(d->gpio))
        return dev_err_probe(&pdev->dev, PTR_ERR(d->gpio), "LED GPIO\n");
    mutex_init(&d->lock);
    INIT_DELAYED_WORK(&d->work, led_work);
    ret = alloc_chrdev_region(&led_devt, 0, 1, GW_LED_DEVICE_NAME);
    if (ret) return ret;
    led_class = GW_CLASS_CREATE(GW_LED_DEVICE_NAME);
    if (IS_ERR(led_class)) {
        ret = PTR_ERR(led_class);
        unregister_chrdev_region(led_devt, 1);
        return ret;
    }
    cdev_init(&d->cdev, &led_fops);
    d->cdev.owner = THIS_MODULE;
    ret = cdev_add(&d->cdev, led_devt, 1);
    if (ret) goto fail;
    d->node = device_create(led_class, &pdev->dev, led_devt, d, "gw_led");
    if (IS_ERR(d->node)) {
        ret = PTR_ERR(d->node);
        cdev_del(&d->cdev);
        goto fail;
    }
    platform_set_drvdata(pdev, d);
    return 0;
fail:
    class_destroy(led_class);
    unregister_chrdev_region(led_devt, 1);
    return ret;
}

static void led_remove(struct platform_device *pdev)
{
    struct led_dev *d = platform_get_drvdata(pdev);
    cancel_delayed_work_sync(&d->work);
    gpiod_set_value_cansleep(d->gpio, 0);
    device_destroy(led_class, led_devt);
    cdev_del(&d->cdev);
    class_destroy(led_class);
    unregister_chrdev_region(led_devt, 1);
}

static const struct of_device_id led_of_match[] = {
    { .compatible = "devlinux,gw-led" }, {}
};
MODULE_DEVICE_TABLE(of, led_of_match);
static struct platform_driver led_driver = {
    .probe = led_probe, .remove = led_remove,
    .driver = { .name = "gw_led", .of_match_table = led_of_match },
};
module_platform_driver(led_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Gateway status LED character driver");
