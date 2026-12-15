#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/uaccess.h>

#include "../br_private.h"

#define MAX_RATE	10125000ULL
#define PERIOD_MS	100
#define SPLIT		5
#define PACE_MARK	0x50414345
#define CNI_BRIDGE	"cni0"

struct pace_vif {
	struct list_head vif_list;
	struct rcu_head rcu;
	struct net_bridge_port *p;
	int id;
	char name[16];
	char ifname[IFNAMSIZ];
	struct proc_dir_entry *dir;

	unsigned int weight;
	unsigned int min_rate;
	unsigned int max_rate;
	atomic64_t remaining_rate;
	u64 share_rate;
	u64 alloc_rate;
	s64 tick_rate;
	atomic64_t used_rate;
	struct sk_buff_head queue;
	atomic64_t queue_bytes;
	u64 image_size;
	unsigned int bandwidth;
	unsigned int latency;
};

struct rate_allocator {
	unsigned int total_weight;
	u64 rate_balance;
	unsigned int num_vif;
	struct timer_list account_timer;
	spinlock_t active_vif_list_lock;
};

static struct rate_allocator ca;
static struct rate_allocator *CA = &ca;
static LIST_HEAD(active_vif_list);
static int vif_cnt = 1;
static unsigned long counter;
static unsigned long tick;
static bool stopping;
static bool busy_reclaim;
module_param(busy_reclaim, bool, 0644);

static struct proc_dir_entry *proc_root_dir;

static void drain_queue(struct pace_vif *vif)
{
	struct sk_buff *skb;

	while ((skb = skb_peek(&vif->queue)) &&
	       atomic64_read(&vif->remaining_rate) >= skb->len) {
		skb = skb_dequeue(&vif->queue);
		atomic64_sub(skb->len, &vif->remaining_rate);
		atomic64_add(skb->len, &vif->used_rate);
		atomic64_sub(skb->len, &vif->queue_bytes);
		skb->mark = PACE_MARK;
		netif_rx(skb);
	}
}

static void rate_accounting(struct timer_list *timer)
{
	struct pace_vif *temp_vif, *next_vif;
	u64 total, weight_left, rate_fair;
	u64 min_rate_calc, max_rate_calc;
	s64 rate_total, rate_left = 0;
	s64 share_total = MAX_RATE;
	u64 share_weight, share;
	u64 remaining_rate;
	s64 old_rate, delta;
	bool seen = false, bound;

	spin_lock(&CA->active_vif_list_lock);
	if (tick++ % SPLIT)
		goto pay;
	counter++;

	total = CA->total_weight;
	weight_left = total;
	share_weight = total;
	if (list_empty(&active_vif_list) || total == 0)
		goto out;

	rate_total = MAX_RATE + CA->rate_balance;

	list_for_each_entry_safe(temp_vif, next_vif, &active_vif_list, vif_list) {
		if (counter % 10 == 0)
			atomic64_set(&temp_vif->used_rate, 0);

		old_rate = atomic64_read(&temp_vif->remaining_rate);
		remaining_rate = old_rate > 0 ? old_rate : 0;

		if (total > 0 && rate_total > 0)
			rate_fair = div64_u64((u64)rate_total * temp_vif->weight +
						(total - 1), total);
		else
			rate_fair = 0;
		remaining_rate += rate_fair;
		temp_vif->alloc_rate = rate_fair;
		weight_left = weight_left > temp_vif->weight ?
			      weight_left - temp_vif->weight : 0;

		if (share_weight > 0 && share_total > 0)
			share = div64_u64((u64)share_total * temp_vif->weight +
					  (share_weight - 1), share_weight);
		else
			share = 0;
		min_rate_calc = (MAX_RATE / 1000) * temp_vif->min_rate;
		max_rate_calc = (MAX_RATE / 1000) * temp_vif->max_rate;
		bound = false;
		if (temp_vif->min_rate && share < min_rate_calc) {
			share = min_rate_calc;
			bound = true;
		} else if (temp_vif->max_rate && share > max_rate_calc) {
			share = max_rate_calc;
			bound = true;
		}
		if (bound) {
			share_total -= share;
			share_weight = share_weight > temp_vif->weight ?
				       share_weight - temp_vif->weight : 0;
		}
		temp_vif->share_rate = share;

		if (!busy_reclaim && (temp_vif->min_rate || temp_vif->max_rate) &&
		    (remaining_rate - rate_fair) * 2 < share)
			remaining_rate = rate_fair;

		if (!temp_vif->min_rate && !temp_vif->max_rate) {
			if (remaining_rate - rate_fair >= share) {
				remaining_rate -= rate_fair;
				temp_vif->alloc_rate = 0;
				if (remaining_rate > MAX_RATE)
					remaining_rate = MAX_RATE;
				total = total > temp_vif->weight ? total - temp_vif->weight : 0;
				if (seen)
					list_move(&temp_vif->vif_list, &active_vif_list);
				if (CA->num_vif == 1)
					remaining_rate = MAX_RATE;
			} else {
				seen = true;
			}
		}

		if (temp_vif->min_rate &&
		    remaining_rate < min_rate_calc) {
			rate_total -= min_rate_calc - remaining_rate;
			rate_total -= rate_fair;
			temp_vif->alloc_rate += min_rate_calc - remaining_rate;
			remaining_rate = min_rate_calc;
			total = total > temp_vif->weight ? total - temp_vif->weight : 0;
			list_move(&temp_vif->vif_list, &active_vif_list);
		} else if (temp_vif->max_rate &&
		    remaining_rate > max_rate_calc) {
			rate_total += remaining_rate - max_rate_calc;
			rate_total -= rate_fair;
			temp_vif->alloc_rate -= min(temp_vif->alloc_rate,
						      remaining_rate - max_rate_calc);
			remaining_rate = max_rate_calc;
			total = total > temp_vif->weight ? total - temp_vif->weight : 0;
			list_move(&temp_vif->vif_list, &active_vif_list);
		}

		delta = (s64)remaining_rate - old_rate;
		temp_vif->tick_rate = delta > 0 ? div_s64(delta, SPLIT) : 0;
		atomic64_add(delta - temp_vif->tick_rate * SPLIT, &temp_vif->remaining_rate);
	}

	CA->rate_balance = rate_left < MAX_RATE ? rate_left : MAX_RATE;

	if (counter % 10 == 9) {
		list_for_each_entry(temp_vif, &active_vif_list, vif_list)
			pr_info("KNU: vif_id:%d, weight:%u, min:%u, max:%u, rate:%llu, extra:%lld, used:%lld\n",
				temp_vif->id, temp_vif->weight, temp_vif->min_rate,
				temp_vif->max_rate, temp_vif->share_rate,
				(s64)(temp_vif->alloc_rate - temp_vif->share_rate),
				atomic64_read(&temp_vif->used_rate));
		pr_info("KNU: rate_total:%lld, balance:%llu\n",
			rate_total, CA->rate_balance);
	}
pay:
	list_for_each_entry(temp_vif, &active_vif_list, vif_list) {
		atomic64_add(temp_vif->tick_rate, &temp_vif->remaining_rate);
		drain_queue(temp_vif);
	}
out:
	spin_unlock(&CA->active_vif_list_lock);
	if (!READ_ONCE(stopping))
		mod_timer(&CA->account_timer, CA->account_timer.expires + msecs_to_jiffies(PERIOD_MS / SPLIT));
}

static bool pay_rate(struct net_bridge_port *p, struct sk_buff *skb)
{
	struct pace_vif *vif = READ_ONCE(p->vif);

	if (skb->mark == PACE_MARK) {
		skb->mark = 0;
		return true;
	}

	if (!vif)
		return true;

	if (skb_queue_empty(&vif->queue)) {
		if (READ_ONCE(CA->num_vif) == 1)
			return true;
		if (atomic64_sub_return(skb->len, &vif->remaining_rate) >= 0) {
			atomic64_add(skb->len, &vif->used_rate);
			return true;
		}
		atomic64_add(skb->len, &vif->remaining_rate);
	}

	if (atomic64_read(&vif->queue_bytes) + skb->len > MAX_RATE)
		return false;
	atomic64_add(skb->len, &vif->queue_bytes);
	skb_queue_tail(&vif->queue, skb_get(skb));
	return false;
}

static ssize_t vif_read(struct file *file, char __user *buf,
			size_t count, loff_t *ppos)
{
	const char *filename = file->f_path.dentry->d_name.name;
	struct pace_vif *vif = PDE_DATA(file_inode(file));
	char temp_buf[32];
	u64 value;
	int len;

	if (!strcmp(filename, "ifname")) {
		len = scnprintf(temp_buf, sizeof(temp_buf), "%s\n", vif->ifname);
		return simple_read_from_buffer(buf, count, ppos, temp_buf, len);
	}

	spin_lock_bh(&CA->active_vif_list_lock);
	if (!strcmp(filename, "min_rate"))
		value = vif->min_rate;
	else if (!strcmp(filename, "max_rate"))
		value = vif->max_rate;
	else if (!strcmp(filename, "weight"))
		value = vif->weight;
	else if (!strcmp(filename, "remaining_rate"))
		value = max_t(s64, atomic64_read(&vif->remaining_rate), 0);
	else if (!strcmp(filename, "used_rate"))
		value = atomic64_read(&vif->used_rate);
	else if (!strcmp(filename, "bandwidth"))
		value = vif->bandwidth;
	else if (!strcmp(filename, "latency"))
		value = vif->latency;
	else
		value = vif->image_size;
	spin_unlock_bh(&CA->active_vif_list_lock);

	len = scnprintf(temp_buf, sizeof(temp_buf), "%llu\n", value);
	return simple_read_from_buffer(buf, count, ppos, temp_buf, len);
}

static ssize_t vif_write(struct file *file, const char __user *user_buffer,
			 size_t count, loff_t *ppos)
{
	const char *filename = file->f_path.dentry->d_name.name;
	struct pace_vif *vif = PDE_DATA(file_inode(file));
	u64 value;
	int err;

	if (!strcmp(filename, "ifname") || !strcmp(filename, "remaining_rate"))
		return -EPERM;

	err = kstrtou64_from_user(user_buffer, count, 10, &value);
	if (err)
		return err;

	if ((!strcmp(filename, "min_rate") || !strcmp(filename, "max_rate")) &&
	    value > 1000)
		return -ERANGE;
	if (strcmp(filename, "image_size") && value > UINT_MAX)
		return -ERANGE;

	spin_lock_bh(&CA->active_vif_list_lock);
	if (!strcmp(filename, "min_rate")) {
		vif->min_rate = value;
	} else if (!strcmp(filename, "max_rate")) {
		vif->max_rate = value;
	} else if (!strcmp(filename, "weight")) {
		CA->total_weight = CA->total_weight - vif->weight + (unsigned int)value;
		vif->weight = value;
	} else if (!strcmp(filename, "image_size")) {
		vif->image_size = value;
	} else if (!strcmp(filename, "used_rate")) {
		atomic64_set(&vif->used_rate, value);
	} else if (!strcmp(filename, "bandwidth")) {
		vif->bandwidth = value;
	} else if (!strcmp(filename, "latency")) {
		vif->latency = value;
	}
	spin_unlock_bh(&CA->active_vif_list_lock);

	pr_info("%s (%s): %s=%llu\n", vif->name, vif->ifname, filename, value);
	return count;
}

static const struct proc_ops vif_opt = {
	.proc_read	= vif_read,
	.proc_write	= vif_write,
	.proc_lseek	= default_llseek,
};

static void free_vif(struct rcu_head *head)
{
	struct pace_vif *vif = container_of(head, struct pace_vif, rcu);

	skb_queue_purge(&vif->queue);
	kfree(vif);
}

static void del_vif(struct net_bridge_port *p)
{
	struct pace_vif *vif = p->vif;

	ASSERT_RTNL();
	if (!vif)
		return;

	pr_info("delete %s (%s)\n", vif->name, vif->ifname);
	WRITE_ONCE(p->vif, NULL);

	proc_remove(vif->dir);

	spin_lock_bh(&CA->active_vif_list_lock);
	list_del(&vif->vif_list);
	CA->total_weight -= vif->weight;
	CA->num_vif--;
	spin_unlock_bh(&CA->active_vif_list_lock);

	call_rcu(&vif->rcu, free_vif);
}

static void new_vif(struct net_bridge_port *p)
{
	static const struct {
		const char *name;
		umode_t mode;
	} files[] = {
		{ "ifname",		0444 },
		{ "image_size",		0666 },
		{ "bandwidth",		0666 },
		{ "latency",		0666 },
		{ "weight",		0666 },
		{ "min_rate",		0666 },
		{ "max_rate",		0666 },
		{ "remaining_rate",	0444 },
		{ "used_rate",		0666 },
	};
	struct pace_vif *vif;
	int i;

	ASSERT_RTNL();

	if (strcmp(p->br->dev->name, CNI_BRIDGE) || p->vif)
		return;

	vif = kzalloc(sizeof(*vif), GFP_KERNEL);
	if (!vif)
		return;

	vif->p = p;
	vif->id = vif_cnt++;
	vif->weight = 1;
	skb_queue_head_init(&vif->queue);
	snprintf(vif->name, sizeof(vif->name), "vif%d", vif->id);
	strscpy(vif->ifname, p->dev->name, sizeof(vif->ifname));

	spin_lock_bh(&CA->active_vif_list_lock);
	list_add(&vif->vif_list, &active_vif_list);
	CA->total_weight += vif->weight;
	CA->num_vif++;
	spin_unlock_bh(&CA->active_vif_list_lock);
	WRITE_ONCE(p->vif, vif);

	vif->dir = proc_mkdir(vif->name, proc_root_dir);
	if (!vif->dir)
		goto fail;
	for (i = 0; i < ARRAY_SIZE(files); i++)
		if (!proc_create_data(files[i].name, files[i].mode, vif->dir,
				      &vif_opt, vif))
			goto fail;

	pr_info("new %s for %s\n", vif->name, vif->ifname);
	return;

fail:
	pr_err("failed to create /proc/oslab/%s\n", vif->name);
	del_vif(p);
}

static const struct br_pace_ops vif_ops = {
	.port_add	= new_vif,
	.port_del	= del_vif,
	.pay		= pay_rate,
};

static int __init vif_init(void)
{
	int err;

	spin_lock_init(&CA->active_vif_list_lock);
	timer_setup(&CA->account_timer, rate_accounting, 0);

	proc_root_dir = proc_mkdir("oslab", NULL);
	if (!proc_root_dir) {
		pr_err("failed to create /proc/oslab\n");
		return -ENOMEM;
	}

	err = br_pace_register(&vif_ops);
	if (err) {
		pr_err("br_pace_register failed: %d\n", err);
		proc_remove(proc_root_dir);
		return err;
	}

	mod_timer(&CA->account_timer, jiffies + msecs_to_jiffies(PERIOD_MS / SPLIT));
	pr_info("rate allocator init (bridge %s, MAX_RATE %llu, period %d ms, split %d)\n",
		CNI_BRIDGE, MAX_RATE, PERIOD_MS, SPLIT);
	return 0;
}

static void __exit vif_exit(void)
{
	struct pace_vif *vif, *next_vif;

	WRITE_ONCE(stopping, true);
	del_timer_sync(&CA->account_timer);

	rtnl_lock();
	br_pace_unregister();
	list_for_each_entry_safe(vif, next_vif, &active_vif_list, vif_list)
		del_vif(vif->p);
	rtnl_unlock();

	proc_remove(proc_root_dir);
	rcu_barrier();
	pr_info("rate allocator exit\n");
}

module_init(vif_init);
module_exit(vif_exit);

MODULE_AUTHOR("Kyungpook National University");
MODULE_DESCRIPTION("OSLAB");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("ver 2.0");
