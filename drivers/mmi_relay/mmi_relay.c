#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/mmi_relay.h>
#include <linux/slab.h>

/* Module clients can remain bound while the platform provider is offline. */
static struct atomic_notifier_head atomic_heads[NUM_DEVS];
static struct blocking_notifier_head blocking_heads[NUM_DEVS];
static DEFINE_MUTEX(relay_lock);
static bool relay_online;

int relay_notifier_fire(notifier_t type, notifier_d dev, unsigned long val, void *v)
{
	if (!READ_ONCE(relay_online))
		return -EINVAL;
	if ((unsigned int)dev >= NUM_DEVS)
		return -EPERM;
	switch (type) {
	case ATOMIC:
		return atomic_notifier_call_chain(&atomic_heads[dev], val, v);
	case BLOCKING:
		return blocking_notifier_call_chain(&blocking_heads[dev], val, v);
	default:
		return -EPERM;
	}
}
EXPORT_SYMBOL_GPL(relay_notifier_fire);

int relay_register_action(notifier_t type, notifier_d dev, struct notifier_block *nb)
{
	int rc;

	if ((unsigned int)dev >= NUM_DEVS || (unsigned int)type >= NUM_TYPES)
		return -EPERM;
	mutex_lock(&relay_lock);
	if (!relay_online) {
		rc = -EINVAL;
		goto out;
	}
	if (type == ATOMIC)
		rc = atomic_notifier_chain_register(&atomic_heads[dev], nb);
	else
		rc = blocking_notifier_chain_register(&blocking_heads[dev], nb);
	if (!rc)
		relay_notifier_fire(type, MMI_RELAY, RELAY_NOTIFY_REGISTER, NULL);
out:
	mutex_unlock(&relay_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(relay_register_action);

int relay_unregister_action(notifier_t type, notifier_d dev, struct notifier_block *nb)
{
	int rc;

	if ((unsigned int)dev >= NUM_DEVS || (unsigned int)type >= NUM_TYPES)
		return -EPERM;
	mutex_lock(&relay_lock);
	if (type == ATOMIC)
		rc = atomic_notifier_chain_unregister(&atomic_heads[dev], nb);
	else
		rc = blocking_notifier_chain_unregister(&blocking_heads[dev], nb);
	if (!rc)
		relay_notifier_fire(type, MMI_RELAY, RELAY_NOTIFY_UNREGISTER, NULL);
	mutex_unlock(&relay_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(relay_unregister_action);

static int mmi_relay_probe(struct platform_device *pdev)
{
	int rc = 0;

	mutex_lock(&relay_lock);
	if (relay_online)
		rc = -EBUSY;
	else
		WRITE_ONCE(relay_online, true);
	mutex_unlock(&relay_lock);
	return rc;
}

static int mmi_relay_remove(struct platform_device *pdev)
{
	mutex_lock(&relay_lock);
	WRITE_ONCE(relay_online, false);
	mutex_unlock(&relay_lock);
	return 0;
}

static const struct of_device_id mmi_relay_mt[] = {
	{.compatible = "mmi,sys-relay"},
	{},
};
MODULE_DEVICE_TABLE(of, mmi_relay_mt);

static struct platform_driver mmi_relay_driver = {
	.probe = mmi_relay_probe,
	.remove = mmi_relay_remove,
	.driver = {
		.name = "mmi_relay",
		.owner = THIS_MODULE,
		.of_match_table = mmi_relay_mt,
	},
};

static int __init mmi_relay_init(void)
{
	notifier_d dev;

	for (dev = 0; dev < NUM_DEVS; dev++) {
		ATOMIC_INIT_NOTIFIER_HEAD(&atomic_heads[dev]);
		BLOCKING_INIT_NOTIFIER_HEAD(&blocking_heads[dev]);
	}
	return platform_driver_register(&mmi_relay_driver);
}

static void __exit mmi_relay_exit(void)
{
	platform_driver_unregister(&mmi_relay_driver);
}

module_init(mmi_relay_init);
module_exit(mmi_relay_exit);

MODULE_ALIAS("platform:mmi_relay");
MODULE_AUTHOR("Motorola Mobility LLC");
MODULE_DESCRIPTION("Motorola Mobility Module Conmmunication Relay");
MODULE_LICENSE("GPL");
