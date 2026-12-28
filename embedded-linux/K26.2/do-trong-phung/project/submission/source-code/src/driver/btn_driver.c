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
#include <linux/workqueue.h>
#include <linux/uaccess.h>
#include <linux/kref.h>
#include <linux/slab.h>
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
    spinlock_t state_lock;
    spinlock_t fifo_lock;
    struct mutex read_lock;
    struct mutex lifecycle_lock;
    struct kref refcount;
    wait_queue_head_t readq;
    struct delayed_work long_press_work;
    u64 last_ns;
    u64 press_ns;
    int last_level;
    bool pressed;
    bool have_last_event;
    bool long_press_sent;
    bool removing;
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

static void btn_dev_release(struct kref *ref)
{
    struct btn_dev *b = container_of(ref, struct btn_dev, refcount);
    kfree(b);
}

static bool btn_has_data(struct btn_dev *b)
{
    unsigned long flags;
    bool ready;
    spin_lock_irqsave(&b->fifo_lock, flags);
    ready = !kfifo_is_empty(&b->fifo);
    spin_unlock_irqrestore(&b->fifo_lock, flags);
    return ready;
}

static void btn_queue_event(struct btn_dev *b, u8 type, u8 level, u64 timestamp)
{
    struct gw_btn_event ev = { .timestamp_ns = timestamp, .type = type, .level = level };
    unsigned long flags;
    bool queued;

    spin_lock_irqsave(&b->fifo_lock, flags);
    queued = kfifo_in(&b->fifo, &ev, 1) == 1;
    spin_unlock_irqrestore(&b->fifo_lock, flags);
    if (queued)
        wake_up_interruptible(&b->readq);
    else
        pr_warn_ratelimited("gw_btn: event queue full; event dropped\n");
}

static void btn_long_press_work(struct work_struct *work)
{
    struct btn_dev *b = container_of(to_delayed_work(work), struct btn_dev,
                                     long_press_work);
    unsigned long flags;
    u64 now = ktime_get_ns();
    bool emit = false;

    spin_lock_irqsave(&b->state_lock, flags);
    if (!READ_ONCE(b->removing) && b->pressed && !b->long_press_sent &&
        now >= b->press_ns && now - b->press_ns >= GW_BTN_LONG_PRESS_NS) {
        b->long_press_sent = true;
        emit = true;
    }
    spin_unlock_irqrestore(&b->state_lock, flags);

    if (emit)
        btn_queue_event(b, GW_BTN_EVENT_LONG_PRESS, 1, now);
}

static irqreturn_t btn_irq_thread(int irq, void *arg)
{
    struct btn_dev *b = arg;
    unsigned long flags;
    u64 now = ktime_get_ns();
    int level = gpiod_get_value_cansleep(b->button);
    bool accepted = false;

    if (level < 0)
        return IRQ_HANDLED;

    spin_lock_irqsave(&b->state_lock, flags);
    if (!READ_ONCE(b->removing) && level != b->last_level &&
        (!b->have_last_event || now < b->last_ns ||
         now - b->last_ns >= DEBOUNCE_NS)) {
        b->last_ns = now;
        b->have_last_event = true;
        b->last_level = level;
        if (level) {
            b->pressed = true;
            b->long_press_sent = false;
            b->press_ns = now;
            accepted = true;
        } else {
            b->pressed = false;
            accepted = true;
        }
    }
    spin_unlock_irqrestore(&b->state_lock, flags);

    if (accepted && level)
        schedule_delayed_work(&b->long_press_work,
                              nsecs_to_jiffies(GW_BTN_LONG_PRESS_NS));
    else if (accepted)
        cancel_delayed_work(&b->long_press_work);

    if (accepted)
        btn_queue_event(b, level ? GW_BTN_EVENT_PRESS : GW_BTN_EVENT_RELEASE,
                        level, now);
    return IRQ_HANDLED;
}

static int btn_open(struct inode *inode, struct file *file)
{
    struct btn_dev *b = container_of(inode->i_cdev, struct btn_dev, cdev);
    int ret = 0;

    mutex_lock(&b->lifecycle_lock);
    if (READ_ONCE(b->removing))
        ret = -ENODEV;
    else {
        kref_get(&b->refcount);
        file->private_data = b;
    }
    mutex_unlock(&b->lifecycle_lock);
    return ret;
}

static int btn_release_file(struct inode *inode, struct file *file)
{
    struct btn_dev *b = file->private_data;
    (void)inode;
    kref_put(&b->refcount, btn_dev_release);
    return 0;
}

static ssize_t btn_read(struct file *file, char __user *buf, size_t count,
                        loff_t *ppos)
{
    struct btn_dev *b = file->private_data;
    struct gw_btn_event ev;
    unsigned long flags;
    int ret;

    if (count < sizeof(ev) || count % sizeof(ev))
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
        if (READ_ONCE(b->removing)) {
            mutex_unlock(&b->read_lock);
            return 0;
        }
        if (file->f_flags & O_NONBLOCK) {
            mutex_unlock(&b->read_lock);
            return -EAGAIN;
        }
        ret = wait_event_interruptible(b->readq,
                                       btn_has_data(b) || READ_ONCE(b->removing));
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
    if (READ_ONCE(b->removing))
        return EPOLLHUP | EPOLLERR;
    return btn_has_data(b) ? EPOLLIN | EPOLLRDNORM : 0;
}

static const struct file_operations btn_fops = {
    .owner = THIS_MODULE, .open = btn_open, .release = btn_release_file,
    .read = btn_read, .poll = btn_poll, .llseek = noop_llseek,
};

static int btn_probe(struct platform_device *pdev)
{
    struct btn_dev *b;
    int ret, level;

    b = kzalloc(sizeof(*b), GFP_KERNEL);
    if (!b)
        return -ENOMEM;
    kref_init(&b->refcount);
    b->button = devm_gpiod_get(&pdev->dev, "button", GPIOD_IN);
    if (IS_ERR(b->button)) {
        ret = dev_err_probe(&pdev->dev, PTR_ERR(b->button), "button GPIO request failed\n");
        kref_put(&b->refcount, btn_dev_release);
        return ret;
    }
    b->irq = gpiod_to_irq(b->button);
    if (b->irq < 0) {
        ret = b->irq;
        kref_put(&b->refcount, btn_dev_release);
        return ret;
    }

    INIT_KFIFO(b->fifo);
    spin_lock_init(&b->state_lock);
    spin_lock_init(&b->fifo_lock);
    mutex_init(&b->read_lock);
    mutex_init(&b->lifecycle_lock);
    init_waitqueue_head(&b->readq);
    INIT_DELAYED_WORK(&b->long_press_work, btn_long_press_work);
    level = gpiod_get_value_cansleep(b->button);
    if (level < 0) {
        kref_put(&b->refcount, btn_dev_release);
        return level;
    }
    b->last_level = level;
    b->pressed = !!level;
    b->press_ns = b->pressed ? ktime_get_ns() : 0;
    b->last_ns = 0;
    b->have_last_event = false;

    ret = request_threaded_irq(b->irq, NULL, btn_irq_thread,
                               IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
                               IRQF_ONESHOT, dev_name(&pdev->dev), b);
    if (ret) {
        kref_put(&b->refcount, btn_dev_release);
        return ret;
    }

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
    if (b->pressed)
        schedule_delayed_work(&b->long_press_work,
                              nsecs_to_jiffies(GW_BTN_LONG_PRESS_NS));
    return 0;

cleanup_class:
    if (!btn_users) {
        class_destroy(btn_class);
        unregister_chrdev_region(btn_devt, 1);
    }
unlock_error:
    mutex_unlock(&btn_global_lock);
    free_irq(b->irq, b);
    cancel_delayed_work_sync(&b->long_press_work);
    kref_put(&b->refcount, btn_dev_release);
    return ret;
}

static void btn_remove(struct platform_device *pdev)
{
    struct btn_dev *b = platform_get_drvdata(pdev);
    unsigned long flags;

    mutex_lock(&b->lifecycle_lock);
    WRITE_ONCE(b->removing, true);
    mutex_unlock(&b->lifecycle_lock);
    spin_lock_irqsave(&b->state_lock, flags);
    b->pressed = false;
    spin_unlock_irqrestore(&b->state_lock, flags);
    free_irq(b->irq, b);
    cancel_delayed_work_sync(&b->long_press_work);
    wake_up_interruptible_all(&b->readq);

    mutex_lock(&btn_global_lock);
    device_destroy(btn_class, b->devt);
    cdev_del(&b->cdev);
    if (--btn_users == 0) {
        class_destroy(btn_class);
        unregister_chrdev_region(btn_devt, 1);
    }
    mutex_unlock(&btn_global_lock);
    kref_put(&b->refcount, btn_dev_release);
}

static const struct of_device_id btn_of_match[] = {
    { .compatible = "devlinux,gw-button" }, {}
};
MODULE_DEVICE_TABLE(of, btn_of_match);
static struct platform_driver btn_driver = {
    .probe = btn_probe, .remove = btn_remove,
    .driver = { .name = "gw_btn", .of_match_table = btn_of_match },
};
module_platform_driver(btn_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Smart Config button character driver with kernel long-press detection");
