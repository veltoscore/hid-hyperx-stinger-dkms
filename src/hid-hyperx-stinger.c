// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  HID driver for Kingston HyperX Cloud Stinger Core Wireless + 7.1 (0951:170b)
 *
 *  Supports flip-to-mute microphone status, wireless connection status,
 *  power-on/power-off firmware glitch filtering, and battery reporting.
 *
 *  Derived from drivers/hid/hid-hyperx.c:
 *  Copyright (c) 2026 Benjamin Blume <benjaminblume@posteo.de>
 *  Copyright (c) 2026 Veltos-Core <veltoscore@proton.me>
 */

#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/hid.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#ifndef USB_VENDOR_ID_KINGSTON
#define USB_VENDOR_ID_KINGSTON				0x0951
#endif
#ifndef USB_DEVICE_ID_KINGSTON_HYPERX_CLOUD_STINGER_CORE_WL
#define USB_DEVICE_ID_KINGSTON_HYPERX_CLOUD_STINGER_CORE_WL	0x170b
#endif

#define HYPERX_STINGER_REPORT_CONSUMER	0x01
#define HYPERX_STINGER_CONSUMER_GLITCH	0x7f

#define HYPERX_STINGER_REPORT_POWER	0x64
#define HYPERX_STINGER_POWER_ON		0x01
#define HYPERX_STINGER_POWER_OFF	0x03

#define HYPERX_STINGER_REPORT_MUTE	0x65
#define HYPERX_STINGER_MUTE_BIT		BIT(2)

#define HYPERX_STINGER_REPORT_FEATURE	0xff
#define HYPERX_STINGER_FEATURE_LEN	64
#define HYPERX_STINGER_RESP_MARKER_2	0x05
#define HYPERX_STINGER_RESP_MARKER_3	0xfe
#define HYPERX_STINGER_RESP_BATTERY	0x0c
#define HYPERX_STINGER_RESP_BATTERY_LEN	0x12
#define HYPERX_STINGER_RESP_NO_REPLY	0x01
#define HYPERX_STINGER_RESP_MIN_LEN	13

#define HYPERX_STINGER_CHG_DISCHARGING	0x03
#define HYPERX_STINGER_CHG_CHARGING	0x05
#define HYPERX_STINGER_CHG_FULL		0x06

#define HYPERX_STINGER_POLL_INTERVAL_MS	60000
#define HYPERX_STINGER_WAKE_DELAY_MS	1000
#define HYPERX_STINGER_MUTE_DELAY_MS	700
#define HYPERX_STINGER_RETRY_DELAY_MS	2000
#define HYPERX_STINGER_PROBE_DELAY_MS	200
#define HYPERX_STINGER_REPLY_DELAY_MS	100
#define HYPERX_STINGER_MAX_MISSES	2
#define HYPERX_STINGER_DISCOVERY_TRIES	2

struct hyperx_drvdata {
	struct hid_device *hdev;
	struct input_dev *input;

	spinlock_t lock; /* Protects connection, mute, battery, and lifecycle */
	bool removed;
	bool suspended;
	bool suspend_auto;

	bool muted;
	bool have_mute_state;
	bool mute_pending;
	unsigned long mute_deadline;
	ktime_t mute_stamp;
	struct delayed_work mute_work;

	/* Wireless headset battery state */
	struct delayed_work battery_work;
	struct power_supply_desc battery_desc;
	struct power_supply *battery;
	unsigned int power_gen;
	bool connected;
	bool battery_valid;
	bool discovery_pending;
	bool power_notify_pending;
	u8 miss_count;
	u8 discovery_retries;
	u8 charge_status;
	u16 voltage_mv;
	u8 capacity;
};

/* Battery voltage lookup tables in mV (0% to 100% in 10% steps) */
static const u16 hyperx_stinger_mv_charging[] = {
	3400, 3831, 3871, 3916, 3930, 3946, 3967, 4000, 4050, 4090, 4130
};

static const u16 hyperx_stinger_mv_discharging[] = {
	3517, 3651, 3700, 3738, 3763, 3785, 3838, 3905, 3954, 4042, 4121
};

static u8 hyperx_stinger_mv_to_capacity(u16 mv, bool charging)
{
	const u16 *table = charging ? hyperx_stinger_mv_charging :
				      hyperx_stinger_mv_discharging;
	const size_t n = ARRAY_SIZE(hyperx_stinger_mv_discharging);
	size_t i;

	BUILD_BUG_ON(ARRAY_SIZE(hyperx_stinger_mv_charging) !=
		     ARRAY_SIZE(hyperx_stinger_mv_discharging));

	if (mv <= table[0])
		return 0;
	if (mv >= table[n - 1])
		return 100;

	for (i = 0; i < n - 1; i++) {
		if (mv < table[i + 1]) {
			u32 span = table[i + 1] - table[i];
			u32 delta = mv - table[i];

			return i * 10 + (delta * 10) / span;
		}
	}

	return 100;
}

static int hyperx_capacity_to_level(bool valid, u8 capacity)
{
	if (!valid)
		return POWER_SUPPLY_CAPACITY_LEVEL_UNKNOWN;
	if (capacity >= 95)
		return POWER_SUPPLY_CAPACITY_LEVEL_FULL;
	if (capacity > 20)
		return POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
	if (capacity > 5)
		return POWER_SUPPLY_CAPACITY_LEVEL_LOW;
	return POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
}

static void hyperx_set_wireless_status(struct hid_device *hdev, bool connected)
{
	struct usb_interface *intf;

	if (!hid_is_usb(hdev))
		return;

	intf = to_usb_interface(hdev->dev.parent);
	usb_set_wireless_status(intf, connected ?
				USB_WIRELESS_STATUS_CONNECTED :
				USB_WIRELESS_STATUS_DISCONNECTED);
}

static void hyperx_request_resume(struct hid_device *hdev)
{
	struct usb_interface *intf;

	if (!hid_is_usb(hdev))
		return;

	intf = to_usb_interface(hdev->dev.parent);
	pm_request_resume(&interface_to_usbdev(intf)->dev);
}

/* Caller must hold drvdata->lock. */
static void hyperx_emit_micmute(struct hyperx_drvdata *drvdata, bool muted)
{
	if (!(drvdata->hdev->claimed & HID_CLAIMED_INPUT) || !drvdata->input)
		return;

	if (drvdata->have_mute_state && muted == drvdata->muted)
		return;

	drvdata->muted = muted;
	drvdata->have_mute_state = true;

	/*
	 * The device reports the resulting absolute state, while KEY_MICMUTE is
	 * a momentary key that userspace acts on as a toggle. Emit one
	 * keypress per state change.
	 */
	input_report_key(drvdata->input, KEY_MICMUTE, 1);
	input_sync(drvdata->input);
	input_report_key(drvdata->input, KEY_MICMUTE, 0);
	input_sync(drvdata->input);
}

/* Caller must hold drvdata->lock and verify !removed, !suspended, battery. */
static void hyperx_stinger_resched_locked(struct hyperx_drvdata *drvdata,
					  unsigned long poll_delay,
					  unsigned long retry_delay)
{
	if ((!drvdata->connected || !drvdata->battery_valid) &&
	    drvdata->discovery_retries < HYPERX_STINGER_DISCOVERY_TRIES) {
		drvdata->discovery_retries++;
		drvdata->discovery_pending = true;
		schedule_delayed_work(&drvdata->battery_work, retry_delay);
	} else {
		drvdata->discovery_retries = 0;
		drvdata->discovery_pending = false;
		if (drvdata->connected)
			schedule_delayed_work(&drvdata->battery_work,
					      poll_delay);
	}
}

static void hyperx_stinger_battery_work(struct work_struct *work)
{
	struct hyperx_drvdata *drvdata =
		container_of(work, struct hyperx_drvdata, battery_work.work);
	/* Vendor feature request header to query headset battery state */
	static const u8 req_hdr[] = {
		HYPERX_STINGER_REPORT_FEATURE,
		0x07, 0x00, 0xfd, 0x04, 0x0c,
		0xf1, 0x02, 0x01, 0x04, 0xf0, 0x0c
	};
	struct hid_device *hdev = drvdata->hdev;
	unsigned long poll_delay =
		msecs_to_jiffies(HYPERX_STINGER_POLL_INTERVAL_MS);
	unsigned long retry_delay =
		msecs_to_jiffies(HYPERX_STINGER_RETRY_DELAY_MS);
	bool old_connected, new_connected = false;
	bool old_valid, valid_sample = false;
	u8 old_status, new_status = 0;
	u8 old_cap, new_cap = 0;
	u16 new_mv = 0;
	bool no_reply = false;
	bool changed;
	unsigned int gen;
	unsigned long flags;
	u8 *buf;
	int ret;

	spin_lock_irqsave(&drvdata->lock, flags);
	if (drvdata->removed || drvdata->suspended) {
		spin_unlock_irqrestore(&drvdata->lock, flags);
		return;
	}
	gen = drvdata->power_gen;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	buf = kzalloc(HYPERX_STINGER_FEATURE_LEN, GFP_KERNEL);
	if (!buf)
		goto out_resched;

	memcpy(buf, req_hdr, sizeof(req_hdr));
	ret = hid_hw_raw_request(hdev, HYPERX_STINGER_REPORT_FEATURE, buf,
				 HYPERX_STINGER_FEATURE_LEN,
				 HID_FEATURE_REPORT, HID_REQ_SET_REPORT);
	if (ret < 0) {
		hid_dbg(hdev, "Failed to send battery request: %d\n", ret);
		if (ret == -ENODEV)
			goto out_enodev;
		goto out_resched;
	}

	msleep(HYPERX_STINGER_REPLY_DELAY_MS);

	spin_lock_irqsave(&drvdata->lock, flags);
	if (drvdata->removed || drvdata->suspended ||
	    gen != drvdata->power_gen) {
		spin_unlock_irqrestore(&drvdata->lock, flags);
		goto out_free;
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);

	memset(buf, 0, HYPERX_STINGER_FEATURE_LEN);
	buf[0] = HYPERX_STINGER_REPORT_FEATURE;
	ret = hid_hw_raw_request(hdev, HYPERX_STINGER_REPORT_FEATURE, buf,
				 HYPERX_STINGER_FEATURE_LEN,
				 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
	if (ret < HYPERX_STINGER_RESP_MIN_LEN) {
		hid_dbg(hdev, "Failed to read battery response: %d\n", ret);
		if (ret == -ENODEV)
			goto out_enodev;
		goto out_resched;
	}

	if (buf[1] == HYPERX_STINGER_RESP_BATTERY_LEN &&
	    buf[2] == HYPERX_STINGER_RESP_MARKER_2 &&
	    buf[3] == HYPERX_STINGER_RESP_MARKER_3 &&
	    buf[4] == HYPERX_STINGER_RESP_BATTERY) {
		bool charging;

		new_connected = true;
		new_status = buf[9];
		new_mv = get_unaligned_le16(&buf[11]);
		valid_sample = (new_status == HYPERX_STINGER_CHG_FULL ||
				new_mv > 0);
		charging = (new_status == HYPERX_STINGER_CHG_CHARGING ||
			    new_status == HYPERX_STINGER_CHG_FULL);
		if (new_status == HYPERX_STINGER_CHG_FULL)
			new_cap = 100;
		else if (valid_sample)
			new_cap = hyperx_stinger_mv_to_capacity(new_mv,
								charging);
	} else if (buf[1] == HYPERX_STINGER_RESP_NO_REPLY && buf[2] == 0x00) {
		no_reply = true;
	} else {
		goto out_resched;
	}

	spin_lock_irqsave(&drvdata->lock, flags);
	if (drvdata->removed || drvdata->suspended ||
	    gen != drvdata->power_gen) {
		spin_unlock_irqrestore(&drvdata->lock, flags);
		goto out_free;
	}

	if (no_reply) {
		if (drvdata->connected &&
		    ++drvdata->miss_count < HYPERX_STINGER_MAX_MISSES) {
			drvdata->discovery_retries = 0;
			drvdata->discovery_pending = false;
			if (drvdata->battery)
				schedule_delayed_work(&drvdata->battery_work,
						      retry_delay);
			spin_unlock_irqrestore(&drvdata->lock, flags);
			goto out_free;
		}
		drvdata->miss_count = 0;
		new_connected = false;
	} else {
		drvdata->miss_count = 0;
	}

	if (!new_connected) {
		drvdata->mute_pending = false;
		cancel_delayed_work(&drvdata->mute_work);
	}

	old_connected = drvdata->connected;
	old_valid = drvdata->battery_valid;
	old_status = drvdata->charge_status;
	old_cap = drvdata->capacity;

	drvdata->connected = new_connected;
	drvdata->battery_valid = new_connected && valid_sample;
	if (drvdata->battery_valid) {
		drvdata->charge_status = new_status;
		drvdata->voltage_mv = new_mv;
		drvdata->capacity = new_cap;
	}

	changed = (old_connected != new_connected) ||
		  (old_valid != drvdata->battery_valid) ||
		  (drvdata->battery_valid &&
		   (old_status != new_status || old_cap != new_cap));
	drvdata->power_notify_pending = false;
	if (old_connected != new_connected)
		hyperx_set_wireless_status(hdev, new_connected);
	if (changed && drvdata->battery)
		power_supply_changed(drvdata->battery);
	if (new_connected && drvdata->battery) {
		hyperx_stinger_resched_locked(drvdata, poll_delay, retry_delay);
	} else {
		drvdata->discovery_retries = 0;
		drvdata->discovery_pending = false;
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);

	goto out_free;

out_resched:
	spin_lock_irqsave(&drvdata->lock, flags);
	if (!drvdata->removed && !drvdata->suspended &&
	    drvdata->battery && gen == drvdata->power_gen) {
		drvdata->miss_count = 0;
		hyperx_stinger_resched_locked(drvdata, poll_delay, retry_delay);
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);
	goto out_free;

out_enodev:
	spin_lock_irqsave(&drvdata->lock, flags);
	if (gen == drvdata->power_gen) {
		drvdata->miss_count = 0;
		drvdata->discovery_retries = 0;
		drvdata->discovery_pending = false;
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);
out_free:
	kfree(buf);
}

static int hyperx_battery_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct hyperx_drvdata *drvdata = power_supply_get_drvdata(psy);
	unsigned long flags;
	bool connected, valid;
	u8 charge_status;
	u16 voltage_mv;
	u8 capacity;

	spin_lock_irqsave(&drvdata->lock, flags);
	connected = drvdata->connected;
	valid = connected && drvdata->battery_valid;
	charge_status = drvdata->charge_status;
	voltage_mv = drvdata->voltage_mv;
	capacity = drvdata->capacity;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	switch (psp) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = drvdata->hdev->name;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Kingston";
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = connected ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (!valid)
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		else if (charge_status == HYPERX_STINGER_CHG_FULL)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (charge_status == HYPERX_STINGER_CHG_CHARGING)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (charge_status == HYPERX_STINGER_CHG_DISCHARGING)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!valid)
			return -ENODATA;
		val->intval = capacity;
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		val->intval = hyperx_capacity_to_level(valid, capacity);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (!valid || !voltage_mv)
			return -ENODATA;
		val->intval = (int)voltage_mv * 1000;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static enum power_supply_property hyperx_battery_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static int hyperx_battery_register(struct hyperx_drvdata *drvdata)
{
	struct power_supply_config cfg = { .drv_data = drvdata };
	struct hid_device *hdev = drvdata->hdev;
	struct power_supply *battery;
	unsigned long flags;
	int ret;

	drvdata->battery_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	drvdata->battery_desc.properties = hyperx_battery_props;
	drvdata->battery_desc.num_properties = ARRAY_SIZE(hyperx_battery_props);
	drvdata->battery_desc.get_property = hyperx_battery_get_property;
	drvdata->battery_desc.name =
		devm_kasprintf(&hdev->dev, GFP_KERNEL, "hyperx_battery_%s",
			       dev_name(&hdev->dev));
	if (!drvdata->battery_desc.name)
		return -ENOMEM;

	battery = power_supply_register(&hdev->dev, &drvdata->battery_desc,
					&cfg);
	if (IS_ERR(battery)) {
		hid_err(hdev, "Failed to register battery: %ld\n",
			PTR_ERR(battery));
		return PTR_ERR(battery);
	}

	ret = power_supply_powers(battery, &hdev->dev);
	if (ret) {
		power_supply_unregister(battery);
		return ret;
	}

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->battery = battery;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	return 0;
}

static void hyperx_stinger_mute_work(struct work_struct *work)
{
	struct hyperx_drvdata *drvdata =
		container_of(work, struct hyperx_drvdata, mute_work.work);
	unsigned long flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	if (drvdata->mute_pending && !drvdata->removed && !drvdata->suspended &&
	    !time_before(jiffies, drvdata->mute_deadline)) {
		drvdata->mute_pending = false;
		hyperx_emit_micmute(drvdata, true);
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);
}

static void hyperx_stinger_teardown(struct hyperx_drvdata *drvdata)
{
	struct power_supply *battery;
	unsigned long flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->removed = true;
	drvdata->mute_pending = false;
	battery = drvdata->battery;
	drvdata->battery = NULL;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	cancel_delayed_work_sync(&drvdata->mute_work);
	cancel_delayed_work_sync(&drvdata->battery_work);
	if (battery)
		power_supply_unregister(battery);
}

static int hyperx_input_configured(struct hid_device *hdev,
				   struct hid_input *hi)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);

	/*
	 * The device exposes several application collections. Prefer the
	 * telephony one, which already advertises KEY_MICMUTE, and fall back
	 * to the first collection otherwise.
	 */
	if (!drvdata->input || test_bit(KEY_MICMUTE, hi->input->keybit)) {
		drvdata->input = hi->input;
		input_set_capability(drvdata->input, EV_KEY, KEY_MICMUTE);
	}

	return 0;
}

static int hyperx_raw_event(struct hid_device *hdev, struct hid_report *report,
			    u8 *data, int size)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);
	unsigned long wake_delay =
		msecs_to_jiffies(HYPERX_STINGER_WAKE_DELAY_MS);
	unsigned long mute_delay =
		msecs_to_jiffies(HYPERX_STINGER_MUTE_DELAY_MS);
	unsigned long flags;
	bool new_connected;

	if (size < 2)
		return 0;

	/*
	 * Firmware emits a 1 ms bogus Consumer Control report (01 7f 00 00 00)
	 * ~30 ms after POWER_ON with VolumeUp, VolumeDown, Mute, and reserved
	 * bits all set, which spuriously toggles output mute. Clear it before
	 * hid-input processes the report.
	 */
	if (data[0] == HYPERX_STINGER_REPORT_CONSUMER &&
	    data[1] == HYPERX_STINGER_CONSUMER_GLITCH) {
		data[1] = 0;
		return 0;
	}

	if (data[0] == HYPERX_STINGER_REPORT_MUTE) {
		bool muted = !!(data[1] & HYPERX_STINGER_MUTE_BIT);

		/*
		 * Firmware emits a spurious muted report ~430 ms before
		 * POWER_OFF (0x64 0x03) without sending an unmuted report on
		 * the next POWER_ON. Defer muted transitions so a pending
		 * shutdown mute is cancelled when POWER_OFF arrives.
		 */
		spin_lock_irqsave(&drvdata->lock, flags);
		if (drvdata->removed) {
			spin_unlock_irqrestore(&drvdata->lock, flags);
			return 0;
		}
		if (muted) {
			if (!drvdata->mute_pending &&
			    (!drvdata->have_mute_state || !drvdata->muted)) {
				drvdata->mute_pending = true;
				drvdata->mute_deadline = jiffies + mute_delay;
				drvdata->mute_stamp = ktime_get_boottime();
				if (!drvdata->suspended)
					mod_delayed_work(system_percpu_wq,
							 &drvdata->mute_work,
							 mute_delay);
				else if (drvdata->suspend_auto)
					hyperx_request_resume(drvdata->hdev);
			}
		} else if (drvdata->mute_pending) {
			drvdata->mute_pending = false;
			cancel_delayed_work(&drvdata->mute_work);
			drvdata->muted = false;
			drvdata->have_mute_state = true;
		} else {
			hyperx_emit_micmute(drvdata, false);
		}
		spin_unlock_irqrestore(&drvdata->lock, flags);
		return 0;
	}

	if (data[0] == HYPERX_STINGER_REPORT_POWER) {
		if (data[1] == HYPERX_STINGER_POWER_ON)
			new_connected = true;
		else if (data[1] == HYPERX_STINGER_POWER_OFF)
			new_connected = false;
		else
			return 0;

		spin_lock_irqsave(&drvdata->lock, flags);
		if (drvdata->removed) {
			spin_unlock_irqrestore(&drvdata->lock, flags);
			return 0;
		}
		drvdata->power_gen++;
		drvdata->miss_count = 0;
		drvdata->discovery_retries = 0;
		drvdata->discovery_pending = new_connected &&
					     drvdata->battery &&
					     !drvdata->battery_valid;
		if (!new_connected) {
			drvdata->mute_pending = false;
			cancel_delayed_work(&drvdata->mute_work);
			drvdata->battery_valid = false;
			cancel_delayed_work(&drvdata->battery_work);
		}
		if (drvdata->connected != new_connected) {
			drvdata->connected = new_connected;
			if (drvdata->suspended) {
				drvdata->power_notify_pending = true;
			} else {
				drvdata->power_notify_pending = false;
				hyperx_set_wireless_status(drvdata->hdev,
							   new_connected);
				if (drvdata->battery)
					power_supply_changed(drvdata->battery);
			}
		}
		if (!drvdata->suspended) {
			if (drvdata->battery && new_connected)
				mod_delayed_work(system_percpu_wq,
						 &drvdata->battery_work,
						 wake_delay);
		} else if (drvdata->suspend_auto &&
			   (drvdata->power_notify_pending || new_connected)) {
			hyperx_request_resume(drvdata->hdev);
		}
		spin_unlock_irqrestore(&drvdata->lock, flags);
	}

	return 0;
}

static int hyperx_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	unsigned long probe_delay =
		msecs_to_jiffies(HYPERX_STINGER_PROBE_DELAY_MS);
	struct hyperx_drvdata *drvdata;
	unsigned long flags;
	int ret;

	drvdata = devm_kzalloc(&hdev->dev, sizeof(*drvdata), GFP_KERNEL);
	if (!drvdata)
		return -ENOMEM;

	drvdata->hdev = hdev;
	spin_lock_init(&drvdata->lock);
	INIT_DELAYED_WORK(&drvdata->mute_work, hyperx_stinger_mute_work);
	INIT_DELAYED_WORK(&drvdata->battery_work, hyperx_stinger_battery_work);
	hid_set_drvdata(hdev, drvdata);

	ret = hid_parse(hdev);
	if (ret)
		return ret;

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret)
		return ret;

	ret = hid_hw_open(hdev);
	if (ret) {
		hyperx_stinger_teardown(drvdata);
		hid_hw_stop(hdev);
		return ret;
	}

	hyperx_set_wireless_status(hdev, false);

	ret = hyperx_battery_register(drvdata);
	if (ret)
		hid_warn(hdev, "Battery reporting unavailable: %d\n", ret);

	spin_lock_irqsave(&drvdata->lock, flags);
	if (!drvdata->removed && !drvdata->suspended && drvdata->battery) {
		drvdata->discovery_pending = true;
		schedule_delayed_work(&drvdata->battery_work, probe_delay);
	}
	spin_unlock_irqrestore(&drvdata->lock, flags);

	return 0;
}

static void hyperx_remove(struct hid_device *hdev)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);

	hyperx_stinger_teardown(drvdata);
	hid_hw_close(hdev);
	hid_hw_stop(hdev);
}

#ifdef CONFIG_PM
/* Caller must hold drvdata->lock. */
static void hyperx_stinger_resume_locked(struct hyperx_drvdata *drvdata,
					 unsigned long battery_delay,
					 bool force_battery,
					 bool expire_mute)
{
	drvdata->suspended = false;
	drvdata->suspend_auto = false;
	if (drvdata->removed)
		return;

	if (drvdata->power_notify_pending) {
		drvdata->power_notify_pending = false;
		hyperx_set_wireless_status(drvdata->hdev, drvdata->connected);
		if (drvdata->battery)
			power_supply_changed(drvdata->battery);
	}

	if (drvdata->mute_pending) {
		s64 elapsed_ms = ktime_ms_delta(ktime_get_boottime(),
						drvdata->mute_stamp);

		if (expire_mute && elapsed_ms >= HYPERX_STINGER_MUTE_DELAY_MS) {
			drvdata->mute_pending = false;
		} else {
			unsigned long delay = 0;

			if (elapsed_ms < HYPERX_STINGER_MUTE_DELAY_MS) {
				u32 rem_ms = HYPERX_STINGER_MUTE_DELAY_MS -
					     (elapsed_ms > 0 ?
					      (u32)elapsed_ms : 0);

				delay = msecs_to_jiffies(rem_ms);
				if (!delay)
					delay = 1;
			}
			drvdata->mute_deadline = jiffies + delay;
			mod_delayed_work(system_percpu_wq, &drvdata->mute_work,
					 delay);
		}
	}

	if (drvdata->battery &&
	    (force_battery || drvdata->connected ||
	     drvdata->discovery_retries || drvdata->discovery_pending)) {
		if (force_battery)
			drvdata->discovery_pending = true;
		mod_delayed_work(system_percpu_wq, &drvdata->battery_work,
				 battery_delay);
	}
}

static int hyperx_suspend(struct hid_device *hdev, pm_message_t message)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);
	unsigned long poll_delay =
		msecs_to_jiffies(HYPERX_STINGER_POLL_INTERVAL_MS);
	unsigned long retry_delay =
		msecs_to_jiffies(HYPERX_STINGER_RETRY_DELAY_MS);
	unsigned long wake_delay =
		msecs_to_jiffies(HYPERX_STINGER_WAKE_DELAY_MS);
	unsigned long flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	if (PMSG_IS_AUTO(message) &&
	    (drvdata->mute_pending || drvdata->miss_count ||
	     drvdata->discovery_retries || drvdata->discovery_pending ||
	     drvdata->power_notify_pending)) {
		spin_unlock_irqrestore(&drvdata->lock, flags);
		return -EBUSY;
	}
	drvdata->suspended = true;
	drvdata->suspend_auto = PMSG_IS_AUTO(message);
	drvdata->mute_pending = false;
	drvdata->miss_count = 0;
	drvdata->discovery_retries = 0;
	if (!PMSG_IS_AUTO(message))
		drvdata->discovery_pending = false;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	cancel_delayed_work_sync(&drvdata->mute_work);
	cancel_delayed_work_sync(&drvdata->battery_work);

	spin_lock_irqsave(&drvdata->lock, flags);
	if (PMSG_IS_AUTO(message) &&
	    (drvdata->mute_pending || drvdata->power_notify_pending ||
	     drvdata->discovery_pending)) {
		unsigned long delay;

		if (drvdata->power_notify_pending && drvdata->connected)
			delay = wake_delay;
		else if (drvdata->connected && !drvdata->battery_valid)
			delay = retry_delay;
		else if (drvdata->discovery_pending)
			delay = wake_delay;
		else
			delay = poll_delay;

		hyperx_stinger_resume_locked(drvdata, delay, false, false);
		spin_unlock_irqrestore(&drvdata->lock, flags);
		return -EBUSY;
	}
	if (!PMSG_IS_AUTO(message))
		drvdata->mute_pending = false;
	spin_unlock_irqrestore(&drvdata->lock, flags);

	return 0;
}

static int hyperx_resume(struct hid_device *hdev)
{
	struct hyperx_drvdata *drvdata = hid_get_drvdata(hdev);
	unsigned long wake_delay =
		msecs_to_jiffies(HYPERX_STINGER_WAKE_DELAY_MS);
	unsigned long flags;

	spin_lock_irqsave(&drvdata->lock, flags);
	drvdata->miss_count = 0;
	drvdata->discovery_retries = 0;
	hyperx_stinger_resume_locked(drvdata, wake_delay, true, true);
	spin_unlock_irqrestore(&drvdata->lock, flags);

	return 0;
}
#endif

static const struct hid_device_id hyperx_devices[] = {
	{ HID_USB_DEVICE(USB_VENDOR_ID_KINGSTON,
			 USB_DEVICE_ID_KINGSTON_HYPERX_CLOUD_STINGER_CORE_WL) },
	{ }
};
MODULE_DEVICE_TABLE(hid, hyperx_devices);

static struct hid_driver hyperx_driver = {
	.name			= "hyperx-stinger",
	.id_table		= hyperx_devices,
	.probe			= hyperx_probe,
	.remove			= hyperx_remove,
	.input_configured	= hyperx_input_configured,
	.raw_event		= hyperx_raw_event,
#ifdef CONFIG_PM
	.suspend		= hyperx_suspend,
	.resume			= hyperx_resume,
	.reset_resume		= hyperx_resume,
#endif
};
module_hid_driver(hyperx_driver);

MODULE_DESCRIPTION("HID driver for HyperX Cloud Stinger Core Wireless + 7.1");
MODULE_AUTHOR("Benjamin Blume <benjaminblume@posteo.de>");
MODULE_AUTHOR("Veltos-Core <veltoscore@proton.me>");
MODULE_LICENSE("GPL");
