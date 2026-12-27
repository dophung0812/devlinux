// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/version.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/poll.h>
#include <linux/kfifo.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/ktime.h>
#include <linux/uaccess.h>
#include "../../include/gw_btn.h"

#define FIFO_EVENTS 64
#define DEBOUNCE_NS (20ULL * NSEC_PER_MSEC)

struct btn_dev {
    struct gpio_desc *button;
    int irq;
    dev_t devt;
    struct cdev cdev;
    struct device *node;
    DECLARE_KFIFO(fifo, struct gw_btn_event, FIFO_EVENTS);
    spinlock_t fifo_lock;
    struct mutex read_lock;
    wait_queue_head_t readq;
    u64 last_ns;
    int last_level;
};

static dev_t btn_devt;
static struct class *btn_class;
static DEFINE_MUTEX(btn_global_lock);
static int btn_users;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define GW_CLASS_CREATE(name) class_create(name)
#else
#define GW_CLASS_CREATE(name) class_create(THIS_MODULE, name)
#endif

static bool btn_has_data(struct btn_dev *b)
{
    unsigned long flags;
    bool ready;
    spin_lock_irqsave(&b->fifo_lock, flags);
    ready = !kfifo_is_empty(&b->fifo);
    spin_unlock_irqrestore(&b->fifo_lock, flags);
    return ready;
}

static irqreturn_t btn_irq_thread(int irq, void *arg)
{
    struct btn_dev *b = arg;
    struct gw_btn_event ev = {0};
    unsigned long flags;
    int level = gpiod_get_value_cansleep(b->button);
    u64 now = ktime_get_ns();

    if (level < 0 || now - b->last_ns < DEBOUNCE_NS || level == b->last_level)
        return IRQ_HANDLED;

    ev.timestamp_ns = now;
    ev.level = level;
    ev.type = level ? GW_BTN_EVENT_PRESS : GW_BTN_EVENT_RELEASE;

    spin_lock_irqsave(&b->fifo_lock, flags);
    if (!kfifo_is_full(&b->fifo))
        kfifo_in(&b->fifo, &ev, 1);
    spin_unlock_irqrestore(&b->fifo_lock, flags);

    b->last_ns = now;
    b->last_level = level;
    wake_up_interruptible(&b->readq);
    return IRQ_HANDLED;
}

static int btn_open(struct inode *inode, struct file *file)
{
    file->private_data = container_of(inode->i_cdev, struct btn_dev, cdev);
    return 0;
}

static ssize_t btn_read(struct file *file, char __user *buf, size_t count,
                        loff_t *ppos)
{
    struct btn_dev *b = file->private_data;
    struct gw_btn_event ev;
    unsigned long flags;
    int ret;

    if (count < sizeof(ev))
        return -EINVAL;
    ret = mutex_lock_interruptible(&b->read_lock);
    if (ret)
        return ret;

    for (;;) {
        spin_lock_irqsave(&b->fifo_lock, flags);
        ret = kfifo_out(&b->fifo, &ev, 1);
        spin_unlock_irqrestore(&b->fifo_lock, flags);
        if (ret)
            break;
        if (file->f_flags & O_NONBLOCK) {
            mutex_unlock(&b->read_lock);
            return -EAGAIN;
        }
        ret = wait_event_interruptible(b->readq, btn_has_data(b));
        if (ret) {
            mutex_unlock(&b->read_lock);
            return ret;
        }
    }
    mutex_unlock(&b->read_lock);
    if (copy_to_user(buf, &ev, sizeof(ev)))
        return -EFAULT;
    return sizeof(ev);
}

static __poll_t btn_poll(struct file *file, poll_table *wait)
{
    struct btn_dev *b = file->private_data;
    poll_wait(file, &b->readq, wait);
    return btn_has_data(b) ? EPOLLIN | EPOLLRDNORM : 0;
}

static const struct file_operations btn_fops = {
    .owner = THIS_MODULE,
    .open = btn_open,
    .read = btn_read,
    .poll = btn_poll,
    .llseek = no_llseek,
};

static int btn_probe(struct platform_device *pdev)
{
    struct btn_dev *b;
    int ret, level;

    b = devm_kzalloc(&pdev->dev, sizeof(*b), GFP_KERNEL);
    if (!b)
        return -ENOMEM;
    b->button = devm_gpiod_get(&pdev->dev, "button", GPIOD_IN);
    if (IS_ERR(b->button))
        return dev_err_probe(&pdev->dev, PTR_ERR(b->button), "button GPIO\n");
    b->irq = gpiod_to_irq(b->button);
    if (b->irq < 0)
        return b->irq;

    INIT_KFIFO(b->fifo);
    spin_lock_init(&b->fifo_lock);
    mutex_init(&b->read_lock);
    init_waitqueue_head(&b->readq);
    level = gpiod_get_value_cansleep(b->button);
    if (level < 0)
        return level;
    b->last_level = level;
    b->last_ns = ktime_get_ns();

    ret = request_threaded_irq(b->irq, NULL, btn_irq_thread,
                               IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
                               IRQF_ONESHOT, dev_name(&pdev->dev), b);
    if (ret)
        return ret;

    mutex_lock(&btn_global_lock);
    if (!btn_users) {
        ret = alloc_chrdev_region(&btn_devt, 0, 1, GW_BTN_DEVICE_NAME);
        if (ret)
            goto unlock_error;
        btn_class = GW_CLASS_CREATE(GW_BTN_DEVICE_NAME);
        if (IS_ERR(btn_class)) {
            ret = PTR_ERR(btn_class);
            unregister_chrdev_region(btn_devt, 1);
            goto unlock_error;
        }
    }
    b->devt = btn_devt;
    cdev_init(&b->cdev, &btn_fops);
    b->cdev.owner = THIS_MODULE;
    ret = cdev_add(&b->cdev, b->devt, 1);
    if (ret)
        goto cleanup_class;
    b->node = device_create(btn_class, &pdev->dev, b->devt, b, "gw_btn");
    if (IS_ERR(b->node)) {
        ret = PTR_ERR(b->node);
        cdev_del(&b->cdev);
        goto cleanup_class;
    }
    btn_users++;
    mutex_unlock(&btn_global_lock);
    platform_set_drvdata(pdev, b);
    return 0;

cleanup_class:
    if (!btn_users) {
        class_destroy(btn_class);
        unregister_chrdev_region(btn_devt, 1);
    }
unlock_error:
    mutex_unlock(&btn_global_lock);
    free_irq(b->irq, b);
    return ret;
}

static void btn_remove(struct platform_device *pdev)
{
    struct btn_dev *b = platform_get_drvdata(pdev);
    free_irq(b->irq, b);
    mutex_lock(&btn_global_lock);
    device_destroy(btn_class, b->devt);
    cdev_del(&b->cdev);
    if (--btn_users == 0) {
        class_destroy(btn_class);
        unregister_chrdev_region(btn_devt, 1);
    }
    mutex_unlock(&btn_global_lock);
}

static const struct of_device_id btn_of_match[] = {
    { .compatible = "devlinux,gw-button" }, {}
};
MODULE_DEVICE_TABLE(of, btn_of_match);

static struct platform_driver btn_driver = {
    .probe = btn_probe,
    .remove = btn_remove,
    .driver = { .name = "gw_btn", .of_match_table = btn_of_match },
};
module_platform_driver(btn_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Smart Config button character driver");
