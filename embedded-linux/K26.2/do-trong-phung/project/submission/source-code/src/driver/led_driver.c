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
#include <linux/kref.h>
#include <linux/slab.h>
#include "../../include/gw_led.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define GW_CLASS_CREATE(name) class_create(name)
#else
#define GW_CLASS_CREATE(name) class_create(THIS_MODULE, name)
#endif

struct led_dev {
    struct gpio_desc *gpio;
    struct delayed_work work;
    struct mutex control_lock;
    struct mutex state_lock;
    struct mutex lifecycle_lock;
    struct kref refcount;
    enum gw_led_mode mode;
    bool on;
    bool removing;
    struct cdev cdev;
    struct device *node;
};
static dev_t led_devt;
static struct class *led_class;

static void led_dev_release(struct kref *ref)
{
    struct led_dev *d = container_of(ref, struct led_dev, refcount);
    kfree(d);
}

static void led_work(struct work_struct *work)
{
    struct led_dev *d = container_of(to_delayed_work(work), struct led_dev, work);

    mutex_lock(&d->state_lock);
    if (!READ_ONCE(d->removing) && d->mode == LED_BLINK) {
        d->on = !d->on;
        gpiod_set_value_cansleep(d->gpio, d->on);
        schedule_delayed_work(&d->work, msecs_to_jiffies(250));
    }
    mutex_unlock(&d->state_lock);
}

static int led_open(struct inode *inode, struct file *file)
{
    struct led_dev *d = container_of(inode->i_cdev, struct led_dev, cdev);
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

static int led_release_file(struct inode *inode, struct file *file)
{
    struct led_dev *d = file->private_data;
    (void)inode;
    kref_put(&d->refcount, led_dev_release);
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

    if (mutex_lock_interruptible(&d->control_lock))
        return -ERESTARTSYS;
    if (READ_ONCE(d->removing)) {
        mutex_unlock(&d->control_lock);
        return -ENODEV;
    }
    cancel_delayed_work_sync(&d->work);
    mutex_lock(&d->state_lock);
    d->mode = mode;
    d->on = (mode == LED_ON);
    gpiod_set_value_cansleep(d->gpio, d->on);
    if (mode == LED_BLINK)
        schedule_delayed_work(&d->work, msecs_to_jiffies(250));
    mutex_unlock(&d->state_lock);
    mutex_unlock(&d->control_lock);
    return count;
}

static const struct file_operations led_fops = {
    .owner = THIS_MODULE, .open = led_open, .release = led_release_file,
    .write = led_write, .llseek = noop_llseek,
};

static int led_probe(struct platform_device *pdev)
{
    struct led_dev *d;
    int ret;

    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (!d)
        return -ENOMEM;
    kref_init(&d->refcount);
    d->gpio = devm_gpiod_get(&pdev->dev, "led", GPIOD_OUT_LOW);
    if (IS_ERR(d->gpio)) {
        ret = dev_err_probe(&pdev->dev, PTR_ERR(d->gpio), "LED GPIO request failed\n");
        kref_put(&d->refcount, led_dev_release);
        return ret;
    }
    mutex_init(&d->control_lock);
    mutex_init(&d->state_lock);
    mutex_init(&d->lifecycle_lock);
    INIT_DELAYED_WORK(&d->work, led_work);

    ret = alloc_chrdev_region(&led_devt, 0, 1, GW_LED_DEVICE_NAME);
    if (ret)
        goto fail_free;
    led_class = GW_CLASS_CREATE(GW_LED_DEVICE_NAME);
    if (IS_ERR(led_class)) {
        ret = PTR_ERR(led_class);
        unregister_chrdev_region(led_devt, 1);
        goto fail_free;
    }
    cdev_init(&d->cdev, &led_fops);
    d->cdev.owner = THIS_MODULE;
    ret = cdev_add(&d->cdev, led_devt, 1);
    if (ret)
        goto fail_class;
    d->node = device_create(led_class, &pdev->dev, led_devt, d, "gw_led");
    if (IS_ERR(d->node)) {
        ret = PTR_ERR(d->node);
        cdev_del(&d->cdev);
        goto fail_class;
    }
    platform_set_drvdata(pdev, d);
    return 0;

fail_class:
    class_destroy(led_class);
    unregister_chrdev_region(led_devt, 1);
fail_free:
    kref_put(&d->refcount, led_dev_release);
    return ret;
}

static void led_remove(struct platform_device *pdev)
{
    struct led_dev *d = platform_get_drvdata(pdev);
    bool work_was_pending;

    mutex_lock(&d->lifecycle_lock);
    WRITE_ONCE(d->removing, true);
    mutex_unlock(&d->lifecycle_lock);
    device_destroy(led_class, led_devt);
    cdev_del(&d->cdev);

    mutex_lock(&d->control_lock);
    work_was_pending = cancel_delayed_work_sync(&d->work);
    if (!work_was_pending)
        dev_dbg(&pdev->dev, "delayed_work was not pending at remove; synchronous cancellation completed\n");
    mutex_lock(&d->state_lock);
    d->mode = LED_OFF;
    d->on = false;
    gpiod_set_value_cansleep(d->gpio, 0);
    mutex_unlock(&d->state_lock);
    mutex_unlock(&d->control_lock);

    class_destroy(led_class);
    unregister_chrdev_region(led_devt, 1);
    kref_put(&d->refcount, led_dev_release);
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
