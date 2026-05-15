/* https://docs.kernel.org/core-api/list.html# */
/* https://embetronicx.com/tutorials/linux/device-drivers/gpio-linux-device-driver-using-raspberry-pi/ */
/* https://embetronicx.com/tutorials/linux/device-drivers/workqueue-in-linux-kernel/#google_vignette */

#include <linux/init.h>        /* module_init, module_exit */
#include <linux/module.h>      /* THIS_MODULE */
#include <linux/fs.h>          /* file_operations, file, register_chrdev_region */
#include <linux/cdev.h>        /* cdev */
#include <linux/uaccess.h>     /* copy_to_user, copy_from_user */
#include <linux/moduleparam.h> /* module_param */
#include <linux/stat.h>        /* S_IRUGO */
#include <linux/kernel.h>      /* printk */
#include <linux/list.h>        /* struct list_head */
#include <linux/slab.h>        /* kzalloc, kmem_cache */
#include <linux/of.h>          /* of_property_read */
#include <linux/device.h>      /* struct class */
#include <linux/err.h>         /* IS_ERR */
#include <linux/hrtimer.h>     /* hrtimer */
#include <linux/interrupt.h>   /* tasklet_struct */
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h> 
#include <linux/gpio.h>


#define CONFIG_DEBOUNCE_SUPPORTED 1 /* check your hardware **/

/* constats */
#define MOD_NAME            "cherep"
#define MAX_DEVICES         4
#define FIRST_MINOR         0
#define DATA_BLOCK_SIZE     256
#define HR_TIMER_PERIOD_SEC 15
#define GPIO_OUT 60
#define GPIO_IN 50

/* data types  */
struct cherep_file_part
{
    char *part_data;
    size_t part_size;
    struct list_head node; /* the aforementioned member */
};

struct cherep_device
{
    struct cdev registrator;
    struct list_head file_parts;
    size_t total_part_size_bytes;
    spinlock_t cherep_lock;
    /* timers internals */
    atomic_t flush_content;
    struct hrtimer cherep_hr_timer;
    struct tasklet_struct cherep_tasklet;
};


/* global function declarations  */
static int __init cherep_init(void);
static void __exit cherep_exit(void);

static int cherep_open(struct inode *node, struct file *filp);
static int cherep_release(struct inode *node, struct file *filp);
static ssize_t cherep_read(struct file *filp, char __user *user_buff, size_t bufsize, loff_t *f_pos);
static ssize_t cherep_write(struct file *filp, const char __user *user_buff, size_t bufsize, loff_t *f_pos);

static enum hrtimer_restart cherep_hr_timer_callback(struct hrtimer *fired_timer);
static void cherep_tasklet_callback(struct tasklet_struct *fired_tasklet);
static void cherep_workqueue_fn(struct work_struct *work);
static irqreturn_t cherep_gpio_irq_handler(int irq, void *dev_id);

/* global variables  */
static struct file_operations cherep_fops = {
    .owner = THIS_MODULE,
    .open = cherep_open,
    .release = cherep_release,
    .read = cherep_read,   /* retrieve data from the device */
    .write = cherep_write, /* send data to the device */
};

static int g_major_num = 0;
module_param(g_major_num, int, S_IRUGO); 

static struct cherep_device cherep_devs[MAX_DEVICES];
static struct class *devclass = NULL; 

static atomic_t g_dev_written = ATOMIC_INIT(0);
static atomic_t g_flush_all_devs = ATOMIC_INIT(0);

DECLARE_WORK(g_worker, cherep_workqueue_fn);

/* function definition */

static int __init cherep_init(void)
{
    int ret, i;
    dev_t device;

    /* gpio and irq configuration */
    ret = gpio_request(GPIO_OUT, MOD_NAME);
    if (ret < 0)
    {
        pr_err("[%s] failed to request gpio [%d]..\n", MOD_NAME, GPIO_OUT);
        return ret;
    }
    gpio_direction_output(GPIO_OUT, 0);

    ret = gpio_request(GPIO_IN, MOD_NAME);
    if (ret < 0)
    {
        pr_err("[%s] failed to request gpio [%d]..\n", MOD_NAME, GPIO_IN);
        gpio_free(GPIO_OUT);
        return ret;
    }
    gpio_direction_input(GPIO_IN);

#if CONFIG_DEBOUNCE_SUPPORTED
    /* Debounce the button with a delay of 5000ms */
    ret = gpio_set_debounce(GPIO_IN, 5000);
    if(ret < 0)
    {
        pr_err("[%s] failed to set debounce of gpio [%d]..\n", MOD_NAME, GPIO_IN);
        gpio_free(GPIO_OUT);
        gpio_free(GPIO_IN);
        return ret;
    }
#endif

    ret = request_irq(gpio_to_irq(GPIO_IN), /* IRQ number */
                      cherep_gpio_irq_handler, /* IRQ handler */
                      IRQ_TYPE_EDGE_FALLING, /* Handler will be called in falling edge */
                      "cherep_device", /* used to identify the device name using this IRQ */
                      NULL /* device id for shared IRQ */
    );
    if (ret)
    {
        pr_err("[%s] failed to request irq..\n", MOD_NAME);
        gpio_free(GPIO_OUT);
        gpio_free(GPIO_IN);
        return ret;
    }


    /* allocate / register device numbers */
    if (g_major_num) 
    {
        device = MKDEV(g_major_num, FIRST_MINOR);
        ret = register_chrdev_region(device, MAX_DEVICES, MOD_NAME);
    }
    else 
    {
        ret = alloc_chrdev_region(&device, FIRST_MINOR, MAX_DEVICES, MOD_NAME);
        g_major_num =  MAJOR(device); /* grab major */
    }
    
    if (ret < 0) 
    {
        pr_err("[%s] failed to register with major [%d]..\n", MOD_NAME, g_major_num);
        return ret;
    }

    devclass = class_create(THIS_MODULE, MOD_NAME);
    if (IS_ERR(devclass))
    {
        ret = PTR_ERR(devclass);
        unregister_chrdev_region(device, MAX_DEVICES);
        return ret;
    }

    /* per-device params init */
    for (i = 0; i < MAX_DEVICES; i++) 
    {
        INIT_LIST_HEAD(&cherep_devs[i].file_parts);
        cherep_devs[i].total_part_size_bytes = 0;

        cdev_init(&cherep_devs[i].registrator, &cherep_fops);
        cherep_devs[i].registrator.owner = THIS_MODULE; /* need to reinitialize one more time */

        ret = cdev_add(&cherep_devs[i].registrator, MKDEV(g_major_num, FIRST_MINOR + i), 1);
        if (ret < 0) 
        {
            pr_err("[%s] failed to notify kernel about device..\n", MOD_NAME);

            while (--i >= 0)
            {
                while (hrtimer_try_to_cancel(&cherep_devs[i].cherep_hr_timer) == -1);
                tasklet_kill(&cherep_devs[i].cherep_tasklet);

                device_destroy(devclass, MKDEV(g_major_num, FIRST_MINOR + i));
                cdev_del(&cherep_devs[i].registrator);
            }
            class_destroy(devclass);
            unregister_chrdev_region(device, MAX_DEVICES);
            return ret;
        }
        device_create(devclass, /* parent */ NULL, 
                      MKDEV(g_major_num, FIRST_MINOR + i), /* drvdata */NULL, 
                      "%s_%d", MOD_NAME, i
                      );

        /* locks init*/
        spin_lock_init(&cherep_devs[i].cherep_lock);
        
        /* timer, tasklet setups */
        hrtimer_init(&cherep_devs[i].cherep_hr_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);

        atomic_set(&cherep_devs[i].flush_content, 0);
        cherep_devs[i].cherep_hr_timer.function = cherep_hr_timer_callback;

        hrtimer_start(&cherep_devs[i].cherep_hr_timer, ktime_set(HR_TIMER_PERIOD_SEC, 0), HRTIMER_MODE_REL);
        tasklet_setup(&cherep_devs[i].cherep_tasklet, cherep_tasklet_callback);
    }

    pr_info("[%s] module installed.\n", MOD_NAME);

    return 0;
}

static void __exit cherep_exit(void)
{
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy; /* temporary storage for safe iteration */
    int i;

    free_irq(gpio_to_irq(GPIO_IN), NULL);
    gpio_free(GPIO_OUT);
    gpio_free(GPIO_IN);
    cancel_work_sync(&g_worker); // carefully with this

    for (i = 0; i < MAX_DEVICES; i++) 
    {
        while (hrtimer_try_to_cancel(&cherep_devs[i].cherep_hr_timer) == -1);
        tasklet_kill(&cherep_devs[i].cherep_tasklet);

        spin_lock_bh(&cherep_devs[i].cherep_lock);
        list_for_each_entry_safe(file_entry, dummy, &cherep_devs[i].file_parts, node)
        {
            list_del(&file_entry->node);
            kfree(file_entry->part_data);
            kfree(file_entry);
        }
        cherep_devs[i].total_part_size_bytes = 0;
        spin_unlock_bh(&cherep_devs[i].cherep_lock);

        device_destroy(devclass, MKDEV(g_major_num, FIRST_MINOR + i));
        cdev_del(&cherep_devs[i].registrator);
    }
    class_destroy(devclass);

    unregister_chrdev_region(MKDEV(g_major_num, FIRST_MINOR), MAX_DEVICES);
    pr_info("[%s] module removed.\n", MOD_NAME);
}

static int cherep_open(struct inode *node, struct file *filp)
{
    struct cherep_device *dev; /* device information */
    int minor;

    minor = iminor(node);
    if (minor < 0 || minor >= MAX_DEVICES)
    {
        pr_err("[%s] minor mismatch..\n", __FUNCTION__);
        return -ENODEV;
    }

    dev = container_of(node->i_cdev, struct cherep_device, registrator);
    if (!dev)
    {
        pr_err("[%s] could not retreive device..\n", __FUNCTION__);
        return -ENODEV;
    }
    filp->private_data = dev; /* for other methods */

    return 0;
}

static int cherep_release(struct inode *node, struct file *filp)
{
	return 0;
}

static ssize_t cherep_read(struct file *filp, char __user *user_buff, size_t bufsize, loff_t *f_pos)
{
    struct cherep_device *dev = filp->private_data;
    struct cherep_file_part *file_entry;
    size_t copied = 0;


    if (*f_pos >= dev->total_part_size_bytes)
    {
        pr_info("[%s] reached end buffer\n", __FUNCTION__);
        return 0;
    }

    spin_lock_bh(&dev->cherep_lock);
    list_for_each_entry(file_entry, &dev->file_parts, node) 
    {
        if (copied + file_entry->part_size > bufsize)
        {
            break;
        }

        if (copy_to_user(user_buff + copied, 
                         file_entry->part_data, 
                         file_entry->part_size))
        {
            pr_err("[%s] unable to copy to user..\n", MOD_NAME);
            return -EINVAL;
        }
        copied += file_entry->part_size;
    }
    spin_unlock_bh(&dev->cherep_lock);
    *f_pos += copied;

    return copied;
}

static ssize_t cherep_write(struct file *filp, const char __user *user_buff, size_t bufsize, loff_t *f_pos)
{
    struct cherep_device *dev = filp->private_data;
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy; /* temporary storage for safe iteration */
    size_t copied = 0;
    size_t remaining = bufsize;
    const char __user *temp = user_buff;

    /* get rid of old content */
    atomic_sub(!!list_empty(&dev->file_parts), &g_dev_written);
    spin_lock_bh(&dev->cherep_lock);
    list_for_each_entry_safe(file_entry, dummy, &dev->file_parts, node)
    {
        list_del(&file_entry->node);
        kfree(file_entry->part_data);
        kfree(file_entry);
    }
    dev->total_part_size_bytes = 0;
    spin_unlock_bh(&dev->cherep_lock);

    while (remaining > 0)
    {
        size_t chunk = min(remaining, (size_t)DATA_BLOCK_SIZE);
        file_entry = kzalloc(sizeof(struct cherep_file_part), GFP_KERNEL);
        if (file_entry == NULL)
        {
            return -ENOMEM;
        }

        file_entry->part_data = kzalloc(chunk, GFP_KERNEL);
        if (file_entry->part_data == NULL)
        {
            kfree(file_entry);
            return -ENOMEM;
        }
        file_entry->part_size = chunk;

        if (copy_from_user(file_entry->part_data, temp, chunk))
        {
            kfree(file_entry->part_data);
            kfree(file_entry);
            return -EINVAL;
        }

        spin_lock_bh(&dev->cherep_lock);
        list_add_tail(&file_entry->node, &dev->file_parts);
        dev->total_part_size_bytes += chunk;
        spin_unlock_bh(&dev->cherep_lock);

        copied += chunk;
        temp += chunk;
        remaining -= chunk;
    }
    *f_pos = copied;
    atomic_add(!!dev->total_part_size_bytes, &g_dev_written);
    schedule_work(&g_worker);

    return copied;
}

static enum hrtimer_restart cherep_hr_timer_callback(struct hrtimer *fired_timer)
{
    struct cherep_device *dev;

    dev = container_of(fired_timer, struct cherep_device, cherep_hr_timer);
    if (!dev)
    {
        goto rearm;
    }
    //todo: ktime??
    pr_info("timer [%p] fired at [%d] ms\n", &dev->cherep_hr_timer, jiffies_to_msecs(jiffies));
    atomic_set(&dev->flush_content, dev->total_part_size_bytes);
    tasklet_schedule(&dev->cherep_tasklet);

rearm:
    hrtimer_forward_now(fired_timer, ktime_set(HR_TIMER_PERIOD_SEC, 0));
    return HRTIMER_RESTART;
}

static void cherep_tasklet_callback(struct tasklet_struct *fired_tasklet)
{
    struct cherep_device *dev;
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy; /* temporary storage for safe iteration */

    dev = container_of(fired_tasklet, struct cherep_device, cherep_tasklet);
    if (!dev)
    {
        return;
    }
    pr_info("tasklet of timer [%p] fired at [%d] ms\n", &dev->cherep_hr_timer, jiffies_to_msecs(jiffies));

    if (atomic_read(&dev->flush_content) != 0)
    {
        atomic_sub(!!list_empty(&dev->file_parts), &g_dev_written);
        spin_lock(&dev->cherep_lock);
        list_for_each_entry_safe(file_entry, dummy, &dev->file_parts, node)
        {
            list_del(&file_entry->node);
            kfree(file_entry->part_data);
            kfree(file_entry);
        }
        dev->total_part_size_bytes = 0;
        spin_unlock(&dev->cherep_lock);
        schedule_work(&g_worker);
    }
}

static void cherep_workqueue_fn(struct work_struct *work)
{
    struct cherep_device *dev;
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy;

    // todo: disable interrupts??

    if (atomic_read(&g_flush_all_devs) == 1)
    {
        atomic_set(&g_flush_all_devs, 0);
        atomic_set(&g_dev_written, 0);

        for (int i = 0; i < MAX_DEVICES; i++)
        {
            dev = &cherep_devs[i];
            spin_lock_bh(&dev->cherep_lock);
            list_for_each_entry_safe(file_entry, dummy, &dev->file_parts, node)
            {
                list_del(&file_entry->node);
                kfree(file_entry->part_data);
                kfree(file_entry);
            }
            spin_unlock_bh(&dev->cherep_lock);
        }
    }
    gpio_set_value(GPIO_OUT, !!atomic_read(&g_dev_written));
}

static irqreturn_t cherep_gpio_irq_handler(int irq, void *dev_id)
{
    pr_info("triggered flushing all devs containment..\n");
    atomic_set(&g_flush_all_devs, 1);
    schedule_work(&g_worker);
    return IRQ_HANDLED;
}

/* main */

MODULE_AUTHOR("Oleksii Kuzminskyi");
MODULE_LICENSE("GPL");

module_init(cherep_init);
module_exit(cherep_exit);