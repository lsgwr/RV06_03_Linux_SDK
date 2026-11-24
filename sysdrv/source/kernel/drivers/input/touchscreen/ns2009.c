// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NS2009 4-wire resistive touchscreen driver
 *
 * The NS2009 uses the same I2C command set and 12-bit data format as the
 * TI TSC2007:
 *
 *   S Addr Wr [A] CMD [A] S Addr Rd [A] [D11-D4] A [D3-D0 xxxx] NA P
 *
 * The controller is polled because the PENIRQ line is not used on the
 * LubanCat RV06 RGB screen connector.
 */

#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input-polldev.h>
#include <linux/input/touchscreen.h>
#include <linux/module.h>
#include <linux/of.h>

#define NS2009_READ_X		0xc0
#define NS2009_READ_Y		0xd0
#define NS2009_READ_Z1		0xe0
#define NS2009_READ_Z2		0xf0

#define NS2009_POLL_INTERVAL	20	/* ms */
#define NS2009_MIN_INTERVAL	10
#define NS2009_MAX_INTERVAL	100

#define NS2009_MAX_12BIT	4095
#define NS2009_X_PLATE_OHMS	300
#define NS2009_MAX_RT		1000

struct ns2009_data {
	struct i2c_client *client;
	struct touchscreen_properties prop;
	bool pressed;
};

static int ns2009_read(struct i2c_client *client, u8 cmd, u16 *val)
{
	u8 buf[2];
	u8 msgbuf = cmd;
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &msgbuf,
		}, {
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = sizeof(buf),
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;

	*val = ((u16)buf[0] << 8 | buf[1]) >> 4;
	return 0;
}

static void ns2009_report_up(struct ns2009_data *ts, struct input_dev *input)
{
	if (!ts->pressed)
		return;

	ts->pressed = false;
	input_report_key(input, BTN_TOUCH, 0);
	input_report_abs(input, ABS_PRESSURE, 0);
	input_sync(input);
}

static void ns2009_poll(struct input_polled_dev *dev)
{
	struct ns2009_data *ts = dev->private;
	struct input_dev *input = dev->input;
	u16 x, y, z1, z2;
	u32 rt, pressure;

	if (ns2009_read(ts->client, NS2009_READ_Z1, &z1) ||
	    ns2009_read(ts->client, NS2009_READ_Z2, &z2)) {
		ns2009_report_up(ts, input);
		return;
	}

	/* No contact: Z1 reads 0 and Z2 never exceeds Z1 */
	if (!z1 || z2 <= z1) {
		ns2009_report_up(ts, input);
		return;
	}

	if (ns2009_read(ts->client, NS2009_READ_X, &x) ||
	    ns2009_read(ts->client, NS2009_READ_Y, &y)) {
		ns2009_report_up(ts, input);
		return;
	}

	/* Touch resistance, see TSC2007/NS2009 application notes */
	rt = (z2 - z1) * x * NS2009_X_PLATE_OHMS / z1;
	rt = (rt + 2047) >> 12;
	if (rt > NS2009_MAX_RT) {
		ns2009_report_up(ts, input);
		return;
	}

	pressure = 255 - rt * 255 / NS2009_MAX_RT;

	touchscreen_report_pos(input, &ts->prop, x, y, false);
	input_report_abs(input, ABS_PRESSURE, pressure);
	input_report_key(input, BTN_TOUCH, 1);
	input_sync(input);
	ts->pressed = true;
}

static int ns2009_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct ns2009_data *ts;
	struct input_polled_dev *poll_dev;
	struct input_dev *input;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EIO;

	ts = devm_kzalloc(&client->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;

	poll_dev = devm_input_allocate_polled_device(&client->dev);
	if (!poll_dev)
		return -ENOMEM;

	poll_dev->private = ts;
	poll_dev->poll = ns2009_poll;
	poll_dev->poll_interval = NS2009_POLL_INTERVAL;
	poll_dev->poll_interval_min = NS2009_MIN_INTERVAL;
	poll_dev->poll_interval_max = NS2009_MAX_INTERVAL;

	input = poll_dev->input;
	input->name = "NS2009 Touchscreen";
	input->id.bustype = BUS_I2C;

	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_abs_params(input, ABS_X, 0, NS2009_MAX_12BIT, 0, 0);
	input_set_abs_params(input, ABS_Y, 0, NS2009_MAX_12BIT, 0, 0);
	input_set_abs_params(input, ABS_PRESSURE, 0, 255, 0, 0);

	/* Handles touchscreen-swapped-x-y / inverted-x / inverted-y */
	touchscreen_parse_properties(input, false, &ts->prop);

	i2c_set_clientdata(client, ts);

	ret = input_register_polled_device(poll_dev);
	if (ret)
		return ret;

	dev_info(&client->dev, "NS2009 touchscreen registered\n");
	return 0;
}

static const struct i2c_device_id ns2009_id[] = {
	{ "ns2009", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ns2009_id);

static const struct of_device_id ns2009_of_match[] = {
	{ .compatible = "novatek,ns2009" },
	{ }
};
MODULE_DEVICE_TABLE(of, ns2009_of_match);

static struct i2c_driver ns2009_driver = {
	.driver = {
		.name = "ns2009",
		.of_match_table = of_match_ptr(ns2009_of_match),
	},
	.probe = ns2009_probe,
	.id_table = ns2009_id,
};
module_i2c_driver(ns2009_driver);

MODULE_AUTHOR("LubanCat");
MODULE_DESCRIPTION("Novatek NS2009 touchscreen driver");
MODULE_LICENSE("GPL v2");
