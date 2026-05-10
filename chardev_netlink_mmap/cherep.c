/* https://docs.kernel.org/core-api/list.html# */
/* https://docs.kernel.org/filesystems/seq_file.html */
/* https://dev.to/zqiu/netlink-communication-between-kernel-and-user-space-2mg1 */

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
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/mm_types.h>
#include <net/sock.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>

/* constats */
#define MOD_NAME           "cherep"
#define MAX_DEVICES        4
#define FIRST_MINOR        0
#define DEFAULT_CHUNK_SIZE 256
#define NETLINK_SERVICE_ID 17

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
    char *mmap_area;
    size_t mmap_size;
};


/* global function declarations  */

    /* init/exit  */
static int __init cherep_init(void);
static void __exit cherep_exit(void);

    /* device operations  */
static int cherep_open(struct inode *node, struct file *filp);
static int cherep_release(struct inode *node, struct file *filp);
static ssize_t cherep_read(struct file *filp, char __user *user_buff, size_t bufsize, loff_t *f_pos);
static ssize_t cherep_write(struct file *filp, const char __user *user_buff, size_t bufsize, loff_t *f_pos);
static int cherep_mmap(struct file *filp, struct vm_area_struct *vma);

    /* seq_file iterators */
static void *cherep_seq_start(struct seq_file *s, loff_t *pos);
static void *cherep_seq_next(struct seq_file *s, void *v, loff_t *pos);
static void cherep_seq_stop(struct seq_file *s, void *v);
static int cherep_seq_show(struct seq_file *s, void *v);

    /* proc*/
static int cherep_proc_open(struct inode *node, struct file *file);

    /* module_param_cb */
int cherep_flush_content(const char *val, const struct kernel_param *kp);

    /* netlink */
static void cherep_netlink_recv_msg(struct sk_buff *skb);

/* global variables  */
static struct file_operations cherep_fops = {
    .owner = THIS_MODULE,
    .open = cherep_open,
    .release = cherep_release,
    .read = cherep_read,   /* retrieve data from the device */
    .write = cherep_write, /* send data to the device */
    .mmap = cherep_mmap,
};

static const struct kernel_param_ops cherep_param_ops = {
        .set = &cherep_flush_content,
        .get = NULL,
};

static const struct seq_operations cherep_seq_ops = {
    .start = cherep_seq_start,
    .next  = cherep_seq_next,
    .stop  = cherep_seq_stop,
    .show  = cherep_seq_show,
};

static const struct proc_ops cherep_proc_ops = {
    .proc_open    = cherep_proc_open,
    .proc_read    = seq_read,
    .proc_lseek   = seq_lseek,
    .proc_release = seq_release,
};

static struct netlink_kernel_cfg cherep_netlink_cfg = {
        .input = cherep_netlink_recv_msg,
    };

static struct cherep_device cherep_devs[MAX_DEVICES];
static struct class *devclass = NULL;

/* module parameters */
static int g_major_num = 0;
module_param(g_major_num, int, S_IRUGO); 

static int g_chunk_size = DEFAULT_CHUNK_SIZE;
module_param(g_chunk_size, int, S_IRUGO);

static int g_user = 0;
module_param_cb(g_user, &cherep_param_ops, &g_user, 0644);

static struct sock *g_netlink_sock;

/* function definition */

static int __init cherep_init(void)
{
    int ret, i;
    dev_t device;
    char name[16];

    /* netlink specificities */
    g_netlink_sock = netlink_kernel_create(&init_net, NETLINK_SERVICE_ID, &cherep_netlink_cfg);
    if (!g_netlink_sock)
    {
        pr_err("[%s] failed to create netlink socket for device\n", MOD_NAME);
        return -EINVAL;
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

    /* initialize each device instance */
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
        
        /* mmap allocation */
        cherep_devs[i].mmap_size = PAGE_SIZE;
        cherep_devs[i].mmap_area = (char *)get_zeroed_page(GFP_KERNEL);
        // todo: error checks

        /* proc entry create*/
        memset(name, 0x00, sizeof(name));
        snprintf(name, sizeof(name), MOD_NAME"%d", i);
        if (!proc_create_data(name, 0, NULL, &cherep_proc_ops, &cherep_devs[i]))
        {
            pr_err("[%s] failed to create /proc/%s%d\n", __FUNCTION__, MOD_NAME, i);
        }
    }

    pr_info("[%s] module installed\n", MOD_NAME);

    return 0;
}

static void __exit cherep_exit(void)
{
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy; /* temporary storage for safe iteration */
    char name[16];
    int i;

    /* remove netlink */
    netlink_kernel_release(g_netlink_sock);

    for (i = 0; i < MAX_DEVICES; i++) 
    {
        list_for_each_entry_safe(file_entry, dummy, &cherep_devs[i].file_parts, node)
        {
            list_del(&file_entry->node);
            kfree(file_entry->part_data);
            kfree(file_entry);
        }
        
        /* remove mmaps */
        if (cherep_devs[i].mmap_area)
        {
            free_page((unsigned long)cherep_devs[i].mmap_area);
        }

        device_destroy(devclass, MKDEV(g_major_num, FIRST_MINOR + i));

        cdev_del(&cherep_devs[i].registrator);

        /* remove proc entries*/
        memset(name, 0x00, sizeof(name));
        snprintf(name, sizeof(name), MOD_NAME"%d", i);
        remove_proc_entry(name, NULL);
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
    list_for_each_entry_safe(file_entry, dummy, &dev->file_parts, node)
    {
        list_del(&file_entry->node);
        kfree(file_entry->part_data);
        kfree(file_entry);
    }
    dev->total_part_size_bytes = 0;

    while (remaining > 0)
    {
        size_t chunk = min(remaining, (size_t)g_chunk_size);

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

        list_add_tail(&file_entry->node, &dev->file_parts);

        dev->total_part_size_bytes += chunk;
        copied += chunk;
        temp += chunk;
        remaining -= chunk;
    }
    *f_pos = copied;

    return copied;
}

static int cherep_mmap(struct file *filp, struct vm_area_struct *vma)
{
    struct cherep_device *dev = filp->private_data;
    unsigned long size = vma->vm_end - vma->vm_start;

    pr_info("[%s] enter..\n", __FUNCTION__);

    if (size > dev->mmap_size)
    {
        pr_err("[%s] user request page exceeds device's..\n", __FUNCTION__);
        return -EINVAL;
    }

    return remap_pfn_range(vma, vma->vm_start, 
                           virt_to_phys(dev->mmap_area) >> PAGE_SHIFT,
                           size, vma->vm_page_prot);
}


int cherep_flush_content(const char *val, const struct kernel_param *kp)
{
    int device_id;
    int ret;
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy; /* temporary storage for safe iteration */

    ret = kstrtoint(val, 10, &device_id);
    if (ret)
    {
        pr_err("[%s] format error..\n", __FUNCTION__);
        return ret;
    }

    if (device_id < 0 || device_id >= MAX_DEVICES)
    {
        pr_err("[%s] incorrect device id..\n", __FUNCTION__);
        return -EINVAL;
    }
    pr_info("[%s] device id [%d]\n", __FUNCTION__, device_id);
    param_set_int(val, kp);
    
    list_for_each_entry_safe(file_entry, dummy, &cherep_devs[device_id].file_parts, node)
    {
        list_del(&file_entry->node);
        kfree(file_entry->part_data);
        kfree(file_entry);
    }
    cherep_devs[device_id].total_part_size_bytes = 0;

    return 0;
}


static void *cherep_seq_start(struct seq_file *s, loff_t *pos)
{
    struct cherep_device *dev = s->private;
    struct cherep_file_part *file_entry;
    struct cherep_file_part *dummy; /* temporary storage for safe iteration */
    loff_t index = 0;

    list_for_each_entry_safe(file_entry, dummy, &dev->file_parts, node)
    {
        if (index == *pos)
        {
            return file_entry;
        }
        ++index;
    }

    return NULL;
}

static void *cherep_seq_next(struct seq_file *s, void *v, loff_t *pos)
{
    struct cherep_device *dev = s->private;
    struct cherep_file_part *file_entry = v;
    struct list_head *head = &dev->file_parts;

    *pos += 1;

    if (file_entry->node.next == head)
        return NULL;

    return list_entry(file_entry->node.next, struct cherep_file_part, node);
}

static void cherep_seq_stop(struct seq_file *s, void *v)
{
    
}

static int cherep_seq_show(struct seq_file *s, void *v)
{
    struct cherep_file_part *part = v;

    seq_printf(s, "block of size [%d]\n", part->part_size);

    return 0;
}


static int cherep_proc_open(struct inode *node, struct file *filp)
{
    int ret;
    struct seq_file *s;

    ret = seq_open(filp, &cherep_seq_ops);
    if (ret)
    {
        pr_err("[%s] failed to open file\n", __FUNCTION__);
        return ret;
    }

    s = filp->private_data;
    s->private = pde_data(node);

    return 0;
}


static void cherep_netlink_recv_msg(struct sk_buff *skb)
{
    char *msg = "Hello from kernel!";
    struct nlmsghdr *nlhead;
    struct sk_buff *skb_out;
    int pid, res, msg_size;

    msg_size = strlen(msg);
    nlhead = nlmsg_hdr(skb); // or :(struct nlmsghdr*)skb->data;
    if (nlmsg_len(nlhead) < 1)
    {
        pr_err("[%s] incorrect incoming message..\n", __FUNCTION__);
        return;
    }

    pr_info("[%s] msg from user: %s\n", __FUNCTION__, (char*)nlmsg_data(nlhead));

    pid = NETLINK_CB(skb).portid; // or: nlhead->nlmsg_pid;

    skb_out = nlmsg_new(msg_size, 0);
    if(!skb_out)
    {
        pr_err("[%s] failed to allocate new skb..\n", __FUNCTION__);
        return;
    }

    nlhead = nlmsg_put(skb_out, 0 /* sender PID (kernel) */, 0 /* sequence number*/, NLMSG_DONE, msg_size, 0 /* flags*/); 
    NETLINK_CB(skb_out).dst_group = 0; /* unicast */
    memcpy(nlmsg_data(nlhead), msg, msg_size);

    res = nlmsg_unicast(g_netlink_sock, skb_out, pid); 

    if(res < 0)
    {
        pr_err("[%s] failed to send back to user..\n", __FUNCTION__);
    }
}

/* main */

MODULE_AUTHOR("Oleksii Kuzminskyi");
MODULE_LICENSE("GPL");

module_init(cherep_init);
module_exit(cherep_exit);