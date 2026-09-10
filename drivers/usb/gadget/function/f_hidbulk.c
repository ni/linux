// SPDX-License-Identifier: GPL-2.0+
/*
 * f_hidbulk.c -- USB HID/Bulk switchable function driver (NI LCI g_lci)
 *
 * Copyright (C) 2012 Nathan Sullivan
 * Based on f_hid.c, Copyright (C) 2010 Fabien Chouteau <fabien.chouteau@barco.com>
 */

#include <linux/kernel.h>
#include <linux/utsname.h>
#include <linux/module.h>
#include <linux/hid.h>
#include <linux/idr.h>
#include <linux/cdev.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/usb/g_hid.h>

#include <linux/usb/func_utils.h>
#include "u_hidbulk.h"

#define HIDG_MINORS	4
static DEFINE_IDA(hidbulk_ida);
static DEFINE_MUTEX(hidbulk_ida_lock); /* protects hidbulk_ida */


//In bulk mode, how many endpoints do we have?
#define BULK_ENDPOINTS 8

//Whether to use interrupt out, or the set_report control request for output
#define USE_INTR_OUT

//How many requests to keep outstanding
#define REQ_COUNT 5

//The minor number of the first hid interface - the one that switches
//to bulk.
#define FIRST_HID_MINOR 0

static int major, minors, bulk_major, bulk_minors;
static struct class *hidg_class;
static struct class *hidg_bulk_class;

/*-------------------------------------------------------------------------*/
/*                            HID gadget struct                            */

struct f_hidg {
	/* configuration */
	unsigned char			bInterfaceSubClass;
	unsigned char			bInterfaceProtocol;
	unsigned short			report_desc_length;
	char				*report_desc;
	unsigned short			report_length;

	/* recv report */
	char				*set_report_buff;
	unsigned short			set_report_length;
	spinlock_t			spinlock;
	wait_queue_head_t		read_queue;
#ifdef USE_INTR_OUT
	struct usb_request		*out_req;
	/* out_req holds an unread report and must be requeued by read() */
	bool				out_req_idle;
#endif

	/* send report */
	struct mutex			lock;
	bool				write_pending;
	wait_queue_head_t		write_queue;
	struct usb_request		*req;

	int				minor;
	/* index within the g_lci gadget; instance 0 owns the shared bulk eps */
	int				index;
	/* open files hold dev through the cdevs, keeping hidg alive */
	struct device			dev;
	struct cdev			*cdev;
	struct cdev			*bulk_cdev;
	/* set by unbind; file ops then fail with -ESHUTDOWN */
	bool				unbound;
	struct usb_function		func;
	struct usb_ep			*in_ep;
#ifdef USE_INTR_OUT
	struct usb_ep			*out_ep;
#endif

	/* endpoints for bulk mode */
	struct usb_ep			*bulk_eps[BULK_ENDPOINTS];
	struct list_head		bulk_reqs[BULK_ENDPOINTS];
	struct list_head		done_bulk_reqs[BULK_ENDPOINTS];
	spinlock_t			bulk_spinlock;
	wait_queue_head_t		bulk_queues[BULK_ENDPOINTS];
};

static inline struct f_hidg *func_to_hidg(struct usb_function *f)
{
	return container_of(f, struct f_hidg, func);
}

static void hidg_release(struct device *dev)
{
	struct f_hidg *hidg = container_of(dev, struct f_hidg, dev);

	kfree(hidg->report_desc);
	kfree(hidg->set_report_buff);
	kfree(hidg);
}

/*-------------------------------------------------------------------------*/
/*                           Static descriptors                            */

static struct usb_interface_descriptor hidg_interface_desc = {
	.bLength		= sizeof(hidg_interface_desc),
	.bDescriptorType	= USB_DT_INTERFACE,
	/* .bInterfaceNumber	= DYNAMIC */
	.bAlternateSetting	= 0,
#ifdef USE_INTR_OUT
	.bNumEndpoints		= 2,
#else
	.bNumEndpoints		= 1,
#endif
	.bInterfaceClass	= USB_CLASS_HID,
	/* .bInterfaceSubClass	= DYNAMIC */
	/* .bInterfaceProtocol	= DYNAMIC */
	/* .iInterface		= DYNAMIC */
};

//Only one of these two alternate descriptors will be used,
//the first HID interface alternates to bulk while others get empty.

//Alternate interface with bulk endpoints
static struct usb_interface_descriptor hidg_bulk_interface_desc = {
	.bLength		= sizeof(hidg_bulk_interface_desc),
	.bDescriptorType	= USB_DT_INTERFACE,
	/* .bInterfaceNumber	= DYNAMIC */
	.bAlternateSetting	= 1,
	.bNumEndpoints		= 8,
	.bInterfaceClass	= USB_CLASS_VENDOR_SPEC,
	/* .bInterfaceSubClass	= DYNAMIC */
	/* .bInterfaceProtocol	= DYNAMIC */
	/* .iInterface		= DYNAMIC */
};

//Alternate interface with no endpoints
static struct usb_interface_descriptor hidg_empty_interface_desc = {
	.bLength		= sizeof(hidg_empty_interface_desc),
	.bDescriptorType	= USB_DT_INTERFACE,
	/* .bInterfaceNumber    = DYNAMIC */
	.bAlternateSetting      = 1,
	.bNumEndpoints          = 0,
	.bInterfaceClass        = USB_CLASS_VENDOR_SPEC,
	/* .bInterfaceSubClass  = DYNAMIC */
	/* .bInterfaceProtocol  = DYNAMIC */
	/* .iInterface          = DYNAMIC */
};

static struct hid_descriptor hidg_desc = {
	.bLength			= sizeof(hidg_desc),
	.bDescriptorType		= HID_DT_HID,
	.bcdHID				= 0x0101,
	.bCountryCode			= 0x00,
	.bNumDescriptors		= 0x1,
	/*.rpt_desc.bDescriptorType	= DYNAMIC */
	/*.rpt_desc.wDescriptorLength	= DYNAMIC */
};

static struct usb_endpoint_descriptor hidg_in_ep_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	/*.wMaxPacketSize	= DYNAMIC */
	.bInterval		= 1, /* FIXME: Add this field in the
				      * HID gadget configuration?
				      * (struct hidg_func_descriptor)
				      */
};

#ifdef USE_INTR_OUT
static struct usb_endpoint_descriptor hidg_out_ep_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	/*.wMaxPacketSize	= DYNAMIC */
	.bInterval		= 1, /* FIXME: Add this field in the
				      * HID gadget configuration?
				      * (struct hidg_func_descriptor)
				      */
};
#endif

static struct usb_endpoint_descriptor hidg_bulk_ep_descs[] = {
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_IN,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_OUT,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_IN,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_OUT,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_IN,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_OUT,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_IN,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	},
	{
		.bLength		= USB_DT_ENDPOINT_SIZE,
		.bDescriptorType	= USB_DT_ENDPOINT,
		.bEndpointAddress	= USB_DIR_OUT,
		.bmAttributes		= USB_ENDPOINT_XFER_BULK,
		/*.wMaxPacketSize	= DYNAMIC */
		/*.bInterval		= DONTCARE */
	}
};

/* index of the first bulk endpoint in hidg_descriptors */
#define BULK_EP_DESCS_INDEX	5

static struct usb_descriptor_header *hidg_descriptors[] = {
	(struct usb_descriptor_header *)&hidg_interface_desc,
	(struct usb_descriptor_header *)&hidg_desc,
	(struct usb_descriptor_header *)&hidg_in_ep_desc,
#ifdef USE_INTR_OUT
	(struct usb_descriptor_header *)&hidg_out_ep_desc,
#endif
	(struct usb_descriptor_header *)&hidg_bulk_interface_desc,
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[0],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[1],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[2],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[3],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[4],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[5],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[6],
	(struct usb_descriptor_header *)&hidg_bulk_ep_descs[7],
	NULL,
};

static struct usb_descriptor_header *hidg_empty_descriptors[] = {
	(struct usb_descriptor_header *)&hidg_interface_desc,
	(struct usb_descriptor_header *)&hidg_desc,
	(struct usb_descriptor_header *)&hidg_in_ep_desc,
#ifdef USE_INTR_OUT
	(struct usb_descriptor_header *)&hidg_out_ep_desc,
#endif
	(struct usb_descriptor_header *)&hidg_empty_interface_desc,
	NULL,
};

/*-------------------------------------------------------------------------*/
/*                              Char Device                                */

static ssize_t f_hidg_read(struct file *file, char __user *buffer,
			size_t count, loff_t *ptr)
{
	struct f_hidg	*hidg     = file->private_data;
	char		*tmp_buff = NULL;
	unsigned long	flags;
#ifdef USE_INTR_OUT
	bool		requeue;
	int		status;
#endif

	if (!count)
		return 0;

	if (!access_ok(buffer, count))
		return -EFAULT;

	spin_lock_irqsave(&hidg->spinlock, flags);

#define READ_COND (hidg->set_report_buff != NULL || hidg->unbound)

	while (!READ_COND) {
		spin_unlock_irqrestore(&hidg->spinlock, flags);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(hidg->read_queue, READ_COND))
			return -ERESTARTSYS;

		spin_lock_irqsave(&hidg->spinlock, flags);
	}

	if (!hidg->set_report_buff) {
		spin_unlock_irqrestore(&hidg->spinlock, flags);
		return -ESHUTDOWN;
	}

	count = min_t(unsigned int, count, hidg->set_report_length);
	tmp_buff = hidg->set_report_buff;
	hidg->set_report_buff = NULL;
	hidg->set_report_length = 0;
#ifdef USE_INTR_OUT
	requeue = hidg->out_req_idle;
	hidg->out_req_idle = false;
#endif

	spin_unlock_irqrestore(&hidg->spinlock, flags);

#ifdef USE_INTR_OUT
	/* unbind frees out_req under hidg->lock */
	if (requeue) {
		mutex_lock(&hidg->lock);
		if (hidg->out_req && hidg->out_ep->enabled) {
			status = usb_ep_queue(hidg->out_ep, hidg->out_req,
					      GFP_KERNEL);
			if (status)
				ERROR(hidg->func.config->cdev,
				      "requeue of HID out req failed: %d\n",
				      status);
		}
		mutex_unlock(&hidg->lock);
	}
#endif

	/* copy to user outside spinlock */
	count -= copy_to_user(buffer, tmp_buff, count);
	kfree(tmp_buff);

	return count;
}

static void f_hidg_req_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_hidg *hidg = (struct f_hidg *)ep->driver_data;

	if (req->status != 0) {
		ERROR(hidg->func.config->cdev,
			"End Point Request ERROR: %d\n", req->status);
	}

	hidg->write_pending = 0;
	wake_up(&hidg->write_queue);
}

static ssize_t f_hidg_write(struct file *file, const char __user *buffer,
			    size_t count, loff_t *offp)
{
	struct f_hidg *hidg  = file->private_data;
	ssize_t status = -ENOMEM;

	if (!access_ok(buffer, count))
		return -EFAULT;

	mutex_lock(&hidg->lock);

#define WRITE_COND (!hidg->write_pending || hidg->unbound)

	/* write queue */
	while (!WRITE_COND) {
		mutex_unlock(&hidg->lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible_exclusive(
				hidg->write_queue, WRITE_COND))
			return -ERESTARTSYS;

		mutex_lock(&hidg->lock);
	}

	if (hidg->unbound || !hidg->req) {
		mutex_unlock(&hidg->lock);
		return -ESHUTDOWN;
	}

	count  = min_t(unsigned int, count, hidg->report_length);
	status = copy_from_user(hidg->req->buf, buffer, count);

	if (status != 0) {
		ERROR(hidg->func.config->cdev,
			"copy_from_user error\n");
		mutex_unlock(&hidg->lock);
		return -EINVAL;
	}

	hidg->req->status   = 0;
	hidg->req->zero     = 0;
	hidg->req->length   = count;
	hidg->req->complete = f_hidg_req_complete;
	hidg->req->context  = hidg;
	hidg->write_pending = 1;

	status = usb_ep_queue(hidg->in_ep, hidg->req, GFP_ATOMIC);
	if (status < 0) {
		ERROR(hidg->func.config->cdev,
			"usb_ep_queue error on int endpoint %zd\n", status);
		hidg->write_pending = 0;
		wake_up(&hidg->write_queue);
	} else {
		status = count;
	}

	mutex_unlock(&hidg->lock);

	return status;
}

static unsigned int f_hidg_poll(struct file *file, poll_table *wait)
{
	struct f_hidg	*hidg  = file->private_data;
	unsigned int	ret = 0;

	poll_wait(file, &hidg->read_queue, wait);
	poll_wait(file, &hidg->write_queue, wait);

	if (WRITE_COND)
		ret |= POLLOUT | POLLWRNORM;

	if (READ_COND)
		ret |= POLLIN | POLLRDNORM;

	return ret;
}

#undef WRITE_COND
#undef READ_COND

static int f_hidg_release(struct inode *inode, struct file *fd)
{
	fd->private_data = NULL;
	return 0;
}

static int f_hidg_open(struct inode *inode, struct file *fd)
{
	struct kobject *parent = inode->i_cdev->kobj.parent;
	struct f_hidg *hidg = container_of(parent, struct f_hidg, dev.kobj);

	fd->private_data = hidg;

	return 0;
}

/*-------------------------------------------------------------------------*/
/*                           Bulk Char Device                              */

/* Called with bulk_spinlock held; unbind has already freed the lists. */
static void hidg_bulk_return_req(struct f_hidg *hidg, int index,
				 struct usb_request *req,
				 struct list_head *list)
{
	if (hidg->unbound) {
		kfree(req->buf);
		usb_ep_free_request(hidg->bulk_eps[index], req);
	} else {
		list_add_tail(&req->list, list);
	}
}

static ssize_t f_hidg_bulk_read(struct file *file, char __user *buffer,
			size_t count, loff_t *ptr)
{
	ssize_t actual = 0;
	struct usb_request *req;
	struct f_hidg *hidg = file->private_data;
	unsigned long flags;
	struct list_head *req_list;
	struct usb_ep *ep;
	int status;
	unsigned long fault;

	/* out eps are every 2N+1 in the list */
	int index = 2 * iminor(file_inode(file)) + 1;

	if (index >= BULK_ENDPOINTS)
		return -EINVAL;

	req_list = &hidg->bulk_reqs[index];
	ep = hidg->bulk_eps[index];

	if (!count)
		return 0;

	if (!access_ok(buffer, count))
		return -EFAULT;

	spin_lock_irqsave(&hidg->bulk_spinlock, flags);

	while (list_empty(req_list) && !hidg->unbound) {
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(hidg->bulk_queues[index],
					     !list_empty(req_list) ||
					     hidg->unbound))
			return -ERESTARTSYS;

		spin_lock_irqsave(&hidg->bulk_spinlock, flags);
	}

	if (hidg->unbound) {
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);
		return -ESHUTDOWN;
	}

	/* dump completed requests into the read buffer */
	while ((size_t)actual < count && !list_empty(req_list)) {
		req = list_first_entry(req_list, struct usb_request, list);

		/* report a failed request on its own, then retire it */
		if (req->status < 0) {
			if (!actual) {
				actual = req->status;
				list_move_tail(&req->list,
					       &hidg->done_bulk_reqs[index]);
			}
			break;
		}

		if (req->actual > count - actual) {
			if (!actual)
				actual = -EINVAL;
			break;
		}

		list_del(&req->list);
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);

		fault = copy_to_user(buffer + actual, req->buf, req->actual);
		if (!fault)
			actual += req->actual;

		/* the bulk alt setting may not be selected yet */
		status = ep->enabled ?
			usb_ep_queue(ep, req, GFP_KERNEL) : -ESHUTDOWN;

		spin_lock_irqsave(&hidg->bulk_spinlock, flags);

		if (status) {
			hidg_bulk_return_req(hidg, index, req,
					     &hidg->done_bulk_reqs[index]);
			if (!actual)
				actual = status;
			break;
		}

		if (fault) {
			actual = -EFAULT;
			break;
		}
	}

	spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);

	return actual;
}

static ssize_t f_hidg_bulk_write(struct file *file, const char __user *buffer,
			    size_t count, loff_t *offp)
{
	struct f_hidg *hidg = file->private_data;
	ssize_t status = -ENOMEM;
	unsigned long flags;
	struct list_head *req_list;
	struct usb_request *req;
	struct usb_ep *ep;

	/* in eps are every 2N in the list */
	int index = 2 * iminor(file_inode(file));

	if (index >= BULK_ENDPOINTS)
		return -EINVAL;

	if (!access_ok(buffer, count))
		return -EFAULT;

	req_list = &hidg->bulk_reqs[index];
	ep = hidg->bulk_eps[index];

	spin_lock_irqsave(&hidg->bulk_spinlock, flags);

	while (list_empty(req_list) && !hidg->unbound) {
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible_exclusive(hidg->bulk_queues[index],
					!list_empty(req_list) || hidg->unbound))
			return -ERESTARTSYS;

		spin_lock_irqsave(&hidg->bulk_spinlock, flags);
	}

	if (hidg->unbound) {
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);
		return -ESHUTDOWN;
	}

	req = list_entry(req_list->next, struct usb_request, list);
	list_del(&req->list);

	spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);

	kfree(req->buf);
	req->buf = kmalloc(count, GFP_KERNEL);

	if (!req->buf) {
		status = -ENOMEM;
	} else if (copy_from_user(req->buf, buffer, count)) {
		status = -EFAULT;
	} else {
		req->status   = 0;
		req->zero     = 1;
		req->length   = count;

		/* the bulk alt setting may not be selected yet */
		status = ep->enabled ? usb_ep_queue(ep, req, GFP_KERNEL) :
				       -ESHUTDOWN;
	}

	if (status < 0) {
		spin_lock_irqsave(&hidg->bulk_spinlock, flags);
		hidg_bulk_return_req(hidg, index, req, req_list);
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);

		return status;
	}

	return count;
}

static int f_hidg_bulk_release(struct inode *inode, struct file *fd)
{
	fd->private_data = NULL;
	return 0;
}

static int f_hidg_bulk_open(struct inode *inode, struct file *fd)
{
	struct kobject *parent = inode->i_cdev->kobj.parent;
	struct f_hidg *hidg = container_of(parent, struct f_hidg, dev.kobj);

	fd->private_data = hidg;

	return 0;
}

/*-------------------------------------------------------------------------*/
/*                                usb_function                             */

static void hidg_set_report_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_hidg *hidg = (struct f_hidg *)req->context;
	char *buff;

	/* Endpoint disabled (reset/set_alt); set_alt requeues out_req. */
	if (req->status == -ESHUTDOWN || req->status == -ECONNRESET)
		return;

	if (req->status || req->actual == 0) {
		if (req->status)
			ERROR(hidg->func.config->cdev, "%s: status %d\n",
			      __func__, req->status);
		goto requeue;
	}

	spin_lock(&hidg->spinlock);

	buff = krealloc(hidg->set_report_buff, req->actual, GFP_ATOMIC);
	if (buff == NULL) {
		spin_unlock(&hidg->spinlock);
		goto requeue;
	}
	hidg->set_report_buff = buff;
	hidg->set_report_length = req->actual;
	memcpy(hidg->set_report_buff, req->buf, req->actual);
#ifdef USE_INTR_OUT
	if (req == hidg->out_req)
		hidg->out_req_idle = true;
#endif

	spin_unlock(&hidg->spinlock);

	wake_up(&hidg->read_queue);
	return;

requeue:
#ifdef USE_INTR_OUT
	if (req == hidg->out_req && usb_ep_queue(ep, req, GFP_ATOMIC))
		ERROR(hidg->func.config->cdev,
		      "requeue of HID out req failed\n");
#endif
}

static void hidg_bulk_complete(struct usb_ep *ep, struct usb_request *req)
{
	struct f_hidg *hidg = ep->driver_data;
	int index = (uintptr_t)req->context;

	/* free completed in reqs, we are done with sent data */
	if (hidg->bulk_eps[index]->desc->bEndpointAddress & USB_DIR_IN) {
		kfree(req->buf);
		req->buf = NULL;
	}

	spin_lock(&hidg->bulk_spinlock);

	list_add_tail(&req->list, &hidg->bulk_reqs[index]);

	spin_unlock(&hidg->bulk_spinlock);

	wake_up(&hidg->bulk_queues[index]);
}

static int hidg_setup(struct usb_function *f,
		const struct usb_ctrlrequest *ctrl)
{
	struct f_hidg			*hidg = func_to_hidg(f);
	struct usb_composite_dev	*cdev = f->config->cdev;
	struct usb_request		*req  = cdev->req;
	int status = 0;
	__u16 value, length;

	value	= __le16_to_cpu(ctrl->wValue);
	length	= __le16_to_cpu(ctrl->wLength);

	VDBG(cdev,
	     "hid_setup crtl_request : bRequestType:0x%x bRequest:0x%x Value:0x%x\n",
	     ctrl->bRequestType, ctrl->bRequest, value);

	switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8
		  | HID_REQ_GET_REPORT):
		VDBG(cdev, "get_report\n");

		/* send an empty report */
		length = min_t(unsigned int, length, hidg->report_length);
		memset(req->buf, 0x0, length);

		goto respond;

	case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8
		  | HID_REQ_GET_PROTOCOL):
		VDBG(cdev, "get_protocol\n");
		goto stall;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8
		  | HID_REQ_SET_REPORT):
		VDBG(cdev, "set_report | wLength=%d\n", length);
		if (length > hidg->report_length)
			goto stall;
		req->context  = hidg;
		req->complete = hidg_set_report_complete;
		goto respond;

	case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8
		  | HID_REQ_SET_PROTOCOL):
		VDBG(cdev, "set_protocol\n");
		goto stall;

	case ((USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_INTERFACE) << 8
		  | USB_REQ_GET_DESCRIPTOR):
		switch (value >> 8) {
		case HID_DT_HID:
			VDBG(cdev, "USB_REQ_GET_DESCRIPTOR: HID\n");
			length = min_t(unsigned short, length,
						   hidg_desc.bLength);
			memcpy(req->buf, &hidg_desc, length);
			goto respond;
		case HID_DT_REPORT:
			VDBG(cdev, "USB_REQ_GET_DESCRIPTOR: REPORT\n");
			length = min_t(unsigned short, length,
						   hidg->report_desc_length);
			memcpy(req->buf, hidg->report_desc, length);
			goto respond;

		default:
			VDBG(cdev, "Unknown decriptor request 0x%x\n",
				 value >> 8);
			goto stall;
		}
		break;

	default:
		VDBG(cdev, "Unknown request 0x%x\n",
			 ctrl->bRequest);
		goto stall;
	}

stall:
	return -EOPNOTSUPP;

respond:
	req->zero = 0;
	req->length = length;
	status = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
	if (status < 0)
		ERROR(cdev, "usb_ep_queue error on ep0 %d\n", value);
	return status;
}

static void hidg_bulk_set_maxpacket(void)
{
	int i = BULK_EP_DESCS_INDEX;

	/* high-speed bulk endpoints must use 512 */
	while (hidg_descriptors[i]) {
		struct usb_endpoint_descriptor *ep_desc =
			(struct usb_endpoint_descriptor *)hidg_descriptors[i];

		ep_desc->wMaxPacketSize = cpu_to_le16(512);

		i++;
	}
}

static int hidg_bulk_enable_eps(struct usb_function *f, struct f_hidg *hidg)
{
	int i;
	int status = 0;

	for (i = 0; i < BULK_ENDPOINTS; i++) {
		if (!hidg->bulk_eps[i])
			continue;

		status = config_ep_by_speed(f->config->cdev->gadget, f,
					    hidg->bulk_eps[i]);
		if (status)
			break;

		status = usb_ep_enable(hidg->bulk_eps[i]);
		if (status < 0)
			break;

		hidg->bulk_eps[i]->driver_data = hidg;
	}
	return status;
}

static int hidg_bulk_alloc_reqs(struct f_hidg *hidg)
{
	int i;

	for (i = 0; i < BULK_ENDPOINTS; i++) {
		int j;

		for (j = 0; j < REQ_COUNT; j++) {
			struct usb_request *req =
				usb_ep_alloc_request(hidg->bulk_eps[i], GFP_KERNEL);

			if (!req)
				return -ENOMEM;

			/* allocate buffers for out reqs, just hang on to in ones */
			if (i % 2 != 0) {
				req->buf = kmalloc(4096, GFP_KERNEL);

				if (!req->buf) {
					usb_ep_free_request(hidg->bulk_eps[i], req);
					return -ENOMEM;
				}
			}
			list_add_tail(&req->list, &hidg->bulk_reqs[i]);
		}
	}
	return 0;
}

static void hidg_bulk_free_reqs(struct f_hidg *hidg)
{
	struct usb_request *req, *safe_req;
	int i;

	for (i = 0; i < BULK_ENDPOINTS; i++) {
		list_splice_init(&hidg->done_bulk_reqs[i], &hidg->bulk_reqs[i]);
		list_for_each_entry_safe(req, safe_req, &hidg->bulk_reqs[i],
					 list) {
			list_del(&req->list);
			kfree(req->buf);
			usb_ep_free_request(hidg->bulk_eps[i], req);
		}
	}
}

static int hidg_bulk_submit_reqs(struct f_hidg *hidg)
{
	int i, status;
	struct usb_request *req, *safe_req;
	unsigned long flags;

	spin_lock_irqsave(&hidg->bulk_spinlock, flags);

	for (i = 0; i < BULK_ENDPOINTS; i++) {
		/* move retired reqs back to the active list */
		list_splice_tail_init(&hidg->done_bulk_reqs[i],
				      &hidg->bulk_reqs[i]);

		list_for_each_entry_safe(req, safe_req,
					 &hidg->bulk_reqs[i], list) {
			req->status	= 0;
			req->zero	= 0;
			req->length	= hidg->bulk_eps[i]->maxpacket;
			req->context	= (void *)(uintptr_t)i;
			req->complete	= hidg_bulk_complete;

			/* submit out reqs, leave in alone */
			if (!(hidg->bulk_eps[i]->desc->bEndpointAddress &
			      USB_DIR_IN)) {
				status = usb_ep_queue(hidg->bulk_eps[i], req,
						      GFP_ATOMIC);

				if (status < 0)
					goto fail;
				list_del(&req->list);
			} else {
				/* let any blocked writes start */
				wake_up(&hidg->bulk_queues[i]);
			}
		}
	}

	spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);
	return 0;

fail:
	spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);
	return status;
}

static void hidg_bulk_disable_eps(struct f_hidg *hidg)
{
	int i;

	/* note that disable synchronously completes outstanding reqs */
	for (i = 0; i < BULK_ENDPOINTS; i++) {
		if (hidg->bulk_eps[i]->driver_data) {
			usb_ep_disable(hidg->bulk_eps[i]);
			hidg->bulk_eps[i]->driver_data = NULL;
		}
	}
}

static void hidg_disable(struct usb_function *f)
{
	struct f_hidg *hidg = func_to_hidg(f);

	usb_ep_disable(hidg->in_ep);
	hidg->in_ep->driver_data = NULL;

#ifdef USE_INTR_OUT
	usb_ep_disable(hidg->out_ep);
	hidg->out_ep->driver_data = NULL;
#endif

	if (hidg->index == 0)
		hidg_bulk_disable_eps(hidg);
}

static int hidg_set_alt(struct usb_function *f, unsigned int intf,
			unsigned int alt)
{
	struct usb_composite_dev		*cdev = f->config->cdev;
	struct f_hidg				*hidg = func_to_hidg(f);
	int status = 0;
#ifdef USE_INTR_OUT
	unsigned long flags;
#endif

	/* alt 1 is bulk on instance 0 and empty on the others */
	if (alt > 1)
		return -EINVAL;

	VDBG(cdev, "%s intf:%d alt:%d\n", __func__, intf, alt);

	if (hidg->in_ep) {
		/* restart endpoint */
		if (hidg->in_ep->driver_data) {
			usb_ep_disable(hidg->in_ep);
			hidg->in_ep->driver_data = NULL;
		}

		if (alt == 0) {
			status = config_ep_by_speed(f->config->cdev->gadget, f,
						    hidg->in_ep);
			if (status) {
				ERROR(cdev, "config_ep_by_speed FAILED!\n");
				goto fail;
			}
			status = usb_ep_enable(hidg->in_ep);
			if (status < 0) {
				ERROR(cdev, "Enable endpoint FAILED!\n");
				goto fail;
			}
			hidg->in_ep->driver_data = hidg;
		}
	}

#ifdef USE_INTR_OUT
	if (hidg->out_ep) {
		/* restart endpoint */
		if (hidg->out_ep->driver_data) {
			usb_ep_disable(hidg->out_ep);
			hidg->out_ep->driver_data = NULL;
		}

		if (alt == 0) {
			status = config_ep_by_speed(f->config->cdev->gadget, f,
						    hidg->out_ep);

			if (status) {
				ERROR(cdev, "config_ep_by_speed FAILED for out!\n");
				goto fail;
			}
			status = usb_ep_enable(hidg->out_ep);
			if (status < 0) {
				ERROR(cdev, "Enable endpoint FAILED! for out\n");
				goto fail;
			}
			hidg->out_ep->driver_data = hidg;

			/* submit first out request */
			hidg->out_req->status   = 0;
			hidg->out_req->zero     = 0;
			hidg->out_req->length   = hidg->report_length;
			hidg->out_req->complete = hidg_set_report_complete;
			hidg->out_req->context  = hidg;

			spin_lock_irqsave(&hidg->spinlock, flags);
			hidg->out_req_idle = false;
			spin_unlock_irqrestore(&hidg->spinlock, flags);

			status = usb_ep_queue(hidg->out_ep, hidg->out_req, GFP_ATOMIC);
			if (status < 0) {
				ERROR(cdev, "Queue HID out req FAILED!\n");
				goto fail;
			}
		}
	}
#endif

	if (hidg->index == 0) {
		/* restart bulk endpoints */
		hidg_bulk_disable_eps(hidg);
		if (alt == 1) {
			/* enable, submit all the requests on bulk out */
			status = hidg_bulk_enable_eps(f, hidg);
			if (status < 0) {
				ERROR(cdev, "Enable bulk eps FAILED!\n");
				goto fail;
			}

			status = hidg_bulk_submit_reqs(hidg);
			if (status < 0) {
				ERROR(cdev, "Submit bulk reqs FAILED!\n");
				goto fail;
			}
		}
	}

fail:
	return status;
}

static int hidg_get_alt(struct usb_function *f, unsigned int interface)
{
	struct f_hidg *hidg = func_to_hidg(f);

	if (hidg->in_ep->driver_data && hidg->out_ep->driver_data)
		return 0;
	else
		return 1;
}

static const struct file_operations f_hidg_fops = {
	.owner		= THIS_MODULE,
	.open		= f_hidg_open,
	.release	= f_hidg_release,
	.write		= f_hidg_write,
	.read		= f_hidg_read,
	.poll		= f_hidg_poll,
	.llseek		= noop_llseek,
};

static const struct file_operations f_hidg_bulk_fops = {
	.owner		= THIS_MODULE,
	.open		= f_hidg_bulk_open,
	.release	= f_hidg_bulk_release,
	.write		= f_hidg_bulk_write,
	.read		= f_hidg_bulk_read,
	.llseek		= noop_llseek,
};

static int hidg_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_ep		*ep;
	struct f_hidg		*hidg = func_to_hidg(f);
	int			status;
	int			i;

	hidg->unbound = false;

	/* allocate instance-specific interface IDs, and patch descriptors */
	status = usb_interface_id(c, f);
	if (status < 0)
		goto fail;
	hidg_interface_desc.bInterfaceNumber = status;
	hidg_bulk_interface_desc.bInterfaceNumber = status;
	hidg_empty_interface_desc.bInterfaceNumber = status;

	/* allocate instance-specific endpoints */
	status = -ENODEV;
	ep = usb_ep_autoconfig(c->cdev->gadget, &hidg_in_ep_desc);
	if (!ep)
		goto fail;
	ep->driver_data = c->cdev;	/* claim */
	hidg->in_ep = ep;

#ifdef USE_INTR_OUT
	ep = usb_ep_autoconfig(c->cdev->gadget, &hidg_out_ep_desc);
	if (!ep)
		goto fail;
	ep->driver_data = c->cdev;
	hidg->out_ep = ep;
#endif

	/* preallocate request and buffer */
	status = -ENOMEM;
	hidg->req = usb_ep_alloc_request(hidg->in_ep, GFP_KERNEL);
	if (!hidg->req)
		goto fail;

#ifdef USE_INTR_OUT
	hidg->out_req = usb_ep_alloc_request(hidg->out_ep, GFP_KERNEL);
	if (!hidg->out_req)
		goto fail;
#endif

	hidg->req->buf = kmalloc(hidg->report_length, GFP_KERNEL);
	if (!hidg->req->buf)
		goto fail;

#ifdef USE_INTR_OUT
	hidg->out_req->buf = kmalloc(hidg->report_length, GFP_KERNEL);
	if (!hidg->out_req->buf)
		goto fail;
#endif

	/* set descriptor dynamic values */
	hidg_interface_desc.bInterfaceSubClass = hidg->bInterfaceSubClass;
	hidg_interface_desc.bInterfaceProtocol = hidg->bInterfaceProtocol;
	hidg_in_ep_desc.wMaxPacketSize =
		cpu_to_le16(min_t(short, hidg->report_length, 64));
#ifdef USE_INTR_OUT
	hidg_out_ep_desc.wMaxPacketSize =
		cpu_to_le16(min_t(short, hidg->report_length, 64));
#endif
	hidg_desc.rpt_desc.bDescriptorType = HID_DT_REPORT;
	hidg_desc.rpt_desc.wDescriptorLength =
		cpu_to_le16(hidg->report_desc_length);

	/* the first intf is special - it can switch to bulk */
	/* others switch to empty for their alternate */
	if (hidg->index == 0) {
		struct usb_endpoint_descriptor **bulk_descs =
			(struct usb_endpoint_descriptor **)
			   &hidg_descriptors[BULK_EP_DESCS_INDEX];

		for (i = 0; bulk_descs[i]; i++) {
			ep = usb_ep_autoconfig(c->cdev->gadget, bulk_descs[i]);
			if (!ep)
				goto fail;

			ep->driver_data = hidg;		/* claim */
			hidg->bulk_eps[i] = ep;
		}
	}

	hidg->set_report_buff = NULL;

	/* copy descriptors */
	if (hidg->index == 0)
		f->fs_descriptors = usb_copy_descriptors(hidg_descriptors);
	else
		f->fs_descriptors = usb_copy_descriptors(hidg_empty_descriptors);

	if (!f->fs_descriptors)
		goto fail;

	if (gadget_is_dualspeed(c->cdev->gadget)) {
		/* usb_ep_autoconfig sets max packet to 64 for fs */
		if (hidg->index == 0) {
			hidg_bulk_set_maxpacket();
			f->hs_descriptors = usb_copy_descriptors(hidg_descriptors);
		} else {
			f->hs_descriptors = usb_copy_descriptors(hidg_empty_descriptors);
		}

		if (!f->hs_descriptors)
			goto fail;
	}

	if (hidg->index == 0) {
		status = hidg_bulk_alloc_reqs(hidg);
		if (status)
			goto fail;
	}

	/* create char device */
	status = -ENOMEM;
	hidg->cdev = cdev_alloc();
	if (!hidg->cdev)
		goto fail;
	hidg->cdev->ops = &f_hidg_fops;

	status = cdev_device_add(hidg->cdev, &hidg->dev);
	if (status) {
		kobject_put(&hidg->cdev->kobj);
		goto fail;
	}

	if (hidg->index == 0) {
		/* create the bulk related char devices */
		status = -ENOMEM;
		hidg->bulk_cdev = cdev_alloc();
		if (!hidg->bulk_cdev)
			goto fail_cdev;
		hidg->bulk_cdev->ops = &f_hidg_bulk_fops;
		cdev_set_parent(hidg->bulk_cdev, &hidg->dev.kobj);

		status = cdev_add(hidg->bulk_cdev, MKDEV(bulk_major, 0),
				  BULK_ENDPOINTS / 2);
		if (status) {
			kobject_put(&hidg->bulk_cdev->kobj);
			goto fail_cdev;
		}

		for (i = 0; i < BULK_ENDPOINTS / 2; i++)
			device_create(hidg_bulk_class, NULL,
				      MKDEV(bulk_major, i), NULL,
				      "hidg_bulk%d", i);
	}

	return 0;

fail_cdev:
	cdev_device_del(hidg->cdev, &hidg->dev);
fail:
	ERROR(f->config->cdev, "%s FAILED\n", __func__);
	if (hidg->index == 0)
		hidg_bulk_free_reqs(hidg);

#ifdef USE_INTR_OUT
	if (hidg->out_req) {
		kfree(hidg->out_req->buf);
		usb_ep_free_request(hidg->out_ep, hidg->out_req);
		hidg->out_req = NULL;
	}
#endif
	if (hidg->req) {
		kfree(hidg->req->buf);
		usb_ep_free_request(hidg->in_ep, hidg->req);
		hidg->req = NULL;
	}

	usb_free_all_descriptors(f);

	return status;
}

static void hidg_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct f_hidg *hidg = func_to_hidg(f);
	unsigned long flags;
	int i;

	/* remove the nodes; files already open keep hidg alive through dev */
	if (hidg->index == 0) {
		for (i = 0; i < BULK_ENDPOINTS / 2; i++)
			device_destroy(hidg_bulk_class, MKDEV(bulk_major, i));
		cdev_del(hidg->bulk_cdev);
	}
	cdev_device_del(hidg->cdev, &hidg->dev);

	WRITE_ONCE(hidg->unbound, true);
	wake_up_all(&hidg->read_queue);
	wake_up_all(&hidg->write_queue);
	for (i = 0; i < BULK_ENDPOINTS; i++)
		wake_up_all(&hidg->bulk_queues[i]);

	/* disable completes a pending write before its request is freed */
	usb_ep_disable(hidg->in_ep);
#ifdef USE_INTR_OUT
	usb_ep_disable(hidg->out_ep);
#endif
	mutex_lock(&hidg->lock);
	kfree(hidg->req->buf);
	usb_ep_free_request(hidg->in_ep, hidg->req);
	hidg->req = NULL;
#ifdef USE_INTR_OUT
	kfree(hidg->out_req->buf);
	usb_ep_free_request(hidg->out_ep, hidg->out_req);
	hidg->out_req = NULL;
#endif
	mutex_unlock(&hidg->lock);

	if (hidg->index == 0) {
		/* disable completes the queued requests back onto the lists */
		for (i = 0; i < BULK_ENDPOINTS; i++)
			usb_ep_disable(hidg->bulk_eps[i]);

		spin_lock_irqsave(&hidg->bulk_spinlock, flags);
		hidg_bulk_free_reqs(hidg);
		spin_unlock_irqrestore(&hidg->bulk_spinlock, flags);
	}

	usb_free_all_descriptors(f);
}


/*-------------------------------------------------------------------------*/
/*                              configfs / alloc                           */

static inline struct f_hidbulk_opts *to_f_hidbulk_opts(struct config_item *item)
{
	return container_of(to_config_group(item), struct f_hidbulk_opts,
			    func_inst.group);
}

static void hidbulk_attr_release(struct config_item *item)
{
	struct f_hidbulk_opts *opts = to_f_hidbulk_opts(item);

	usb_put_function_instance(&opts->func_inst);
}

static struct configfs_item_operations hidbulk_item_ops = {
	.release	= hidbulk_attr_release,
};

#define F_HIDBULK_OPT(name, prec, limit)				\
static ssize_t f_hidbulk_opts_##name##_show(struct config_item *item, char *page)\
{									\
	struct f_hidbulk_opts *opts = to_f_hidbulk_opts(item);		\
	int result;							\
									\
	mutex_lock(&opts->lock);					\
	result = sprintf(page, "%d\n", opts->name);			\
	mutex_unlock(&opts->lock);					\
									\
	return result;							\
}									\
									\
static ssize_t f_hidbulk_opts_##name##_store(struct config_item *item,	\
					 const char *page, size_t len)	\
{									\
	struct f_hidbulk_opts *opts = to_f_hidbulk_opts(item);		\
	int ret;							\
	u##prec num;							\
									\
	mutex_lock(&opts->lock);					\
	if (opts->refcnt) {						\
		ret = -EBUSY;						\
		goto end;						\
	}								\
									\
	ret = kstrtou##prec(page, 0, &num);				\
	if (ret)							\
		goto end;						\
									\
	if (num > limit) {						\
		ret = -EINVAL;						\
		goto end;						\
	}								\
	opts->name = num;						\
	ret = len;							\
									\
end:									\
	mutex_unlock(&opts->lock);					\
	return ret;							\
}									\
									\
CONFIGFS_ATTR(f_hidbulk_opts_, name)

F_HIDBULK_OPT(subclass, 8, 255);
F_HIDBULK_OPT(protocol, 8, 255);
F_HIDBULK_OPT(report_length, 16, 65535);
F_HIDBULK_OPT(index, 8, 255);

static ssize_t f_hidbulk_opts_report_desc_show(struct config_item *item,
					       char *page)
{
	struct f_hidbulk_opts *opts = to_f_hidbulk_opts(item);
	int result;

	mutex_lock(&opts->lock);
	result = opts->report_desc_length;
	memcpy(page, opts->report_desc, opts->report_desc_length);
	mutex_unlock(&opts->lock);

	return result;
}

static ssize_t f_hidbulk_opts_report_desc_store(struct config_item *item,
						const char *page, size_t len)
{
	struct f_hidbulk_opts *opts = to_f_hidbulk_opts(item);
	int ret = -EBUSY;
	char *d;

	mutex_lock(&opts->lock);

	if (opts->refcnt)
		goto end;
	if (len > PAGE_SIZE) {
		ret = -ENOSPC;
		goto end;
	}
	d = kmemdup(page, len, GFP_KERNEL);
	if (!d) {
		ret = -ENOMEM;
		goto end;
	}
	kfree(opts->report_desc);
	opts->report_desc = d;
	opts->report_desc_length = len;
	opts->report_desc_alloc = true;
	ret = len;
end:
	mutex_unlock(&opts->lock);
	return ret;
}

CONFIGFS_ATTR(f_hidbulk_opts_, report_desc);

static ssize_t f_hidbulk_opts_dev_show(struct config_item *item, char *page)
{
	struct f_hidbulk_opts *opts = to_f_hidbulk_opts(item);

	return sprintf(page, "%d:%d\n", major, opts->minor);
}

CONFIGFS_ATTR_RO(f_hidbulk_opts_, dev);

static struct configfs_attribute *hidbulk_attrs[] = {
	&f_hidbulk_opts_attr_subclass,
	&f_hidbulk_opts_attr_protocol,
	&f_hidbulk_opts_attr_report_length,
	&f_hidbulk_opts_attr_index,
	&f_hidbulk_opts_attr_report_desc,
	&f_hidbulk_opts_attr_dev,
	NULL,
};

static struct config_item_type hidbulk_func_type = {
	.ct_item_ops	= &hidbulk_item_ops,
	.ct_attrs	= hidbulk_attrs,
	.ct_owner	= THIS_MODULE,
};

/*
 * Two char-device regions: /dev/hidgN (interrupt) and /dev/hidg_bulkN (bulk).
 * Set up on first instance, torn down when the last instance goes away
 * (mirrors f_hid.c's ghid_setup, kept static/distinct to avoid clashing with
 * the stock f_hid driver).
 */
static int hidbulk_chardev_setup(int count)
{
	int status;
	dev_t dev;

	hidg_class = class_create("hidgb");
	if (IS_ERR(hidg_class)) {
		status = PTR_ERR(hidg_class);
		hidg_class = NULL;
		return status;
	}

	status = alloc_chrdev_region(&dev, 0, count, "hidgb");
	if (status) {
		class_destroy(hidg_class);
		hidg_class = NULL;
		return status;
	}
	major = MAJOR(dev);
	minors = count;

	hidg_bulk_class = class_create("hidg_bulk");
	if (IS_ERR(hidg_bulk_class)) {
		status = PTR_ERR(hidg_bulk_class);
		hidg_bulk_class = NULL;
		goto err_bulk_class;
	}

	status = alloc_chrdev_region(&dev, 0, BULK_ENDPOINTS, "hidg_bulk");
	if (status) {
		class_destroy(hidg_bulk_class);
		hidg_bulk_class = NULL;
		goto err_bulk_class;
	}
	bulk_major = MAJOR(dev);
	bulk_minors = BULK_ENDPOINTS;

	return 0;

err_bulk_class:
	unregister_chrdev_region(MKDEV(major, 0), minors);
	major = minors = 0;
	class_destroy(hidg_class);
	hidg_class = NULL;
	return status;
}

static void hidbulk_chardev_cleanup(void)
{
	if (bulk_major) {
		unregister_chrdev_region(MKDEV(bulk_major, 0), bulk_minors);
		bulk_major = bulk_minors = 0;
	}
	if (hidg_bulk_class) {
		class_destroy(hidg_bulk_class);
		hidg_bulk_class = NULL;
	}
	if (major) {
		unregister_chrdev_region(MKDEV(major, 0), minors);
		major = minors = 0;
	}
	if (hidg_class) {
		class_destroy(hidg_class);
		hidg_class = NULL;
	}
}

static inline int hidbulk_get_minor(void)
{
	int ret;

	ret = ida_alloc_max(&hidbulk_ida, HIDG_MINORS - 1, GFP_KERNEL);

	return ret == -ENOSPC ? -ENODEV : ret;
}

static inline void hidbulk_put_minor(int minor)
{
	ida_free(&hidbulk_ida, minor);
}

static void hidbulk_free_inst(struct usb_function_instance *f)
{
	struct f_hidbulk_opts *opts;

	opts = container_of(f, struct f_hidbulk_opts, func_inst);

	mutex_lock(&hidbulk_ida_lock);

	hidbulk_put_minor(opts->minor);
	if (ida_is_empty(&hidbulk_ida))
		hidbulk_chardev_cleanup();

	mutex_unlock(&hidbulk_ida_lock);

	if (opts->report_desc_alloc)
		kfree(opts->report_desc);

	kfree(opts);
}

static struct usb_function_instance *hidbulk_alloc_inst(void)
{
	struct f_hidbulk_opts *opts;
	struct usb_function_instance *ret;
	int status = 0;

	opts = kzalloc(sizeof(*opts), GFP_KERNEL);
	if (!opts)
		return ERR_PTR(-ENOMEM);
	mutex_init(&opts->lock);
	opts->func_inst.free_func_inst = hidbulk_free_inst;
	ret = &opts->func_inst;

	mutex_lock(&hidbulk_ida_lock);

	if (ida_is_empty(&hidbulk_ida)) {
		status = hidbulk_chardev_setup(HIDG_MINORS);
		if (status) {
			ret = ERR_PTR(status);
			kfree(opts);
			goto unlock;
		}
	}

	opts->minor = hidbulk_get_minor();
	if (opts->minor < 0) {
		ret = ERR_PTR(opts->minor);
		kfree(opts);
		if (ida_is_empty(&hidbulk_ida))
			hidbulk_chardev_cleanup();
		goto unlock;
	}
	config_group_init_type_name(&opts->func_inst.group, "",
				    &hidbulk_func_type);

unlock:
	mutex_unlock(&hidbulk_ida_lock);
	return ret;
}

static void hidbulk_free(struct usb_function *f)
{
	struct f_hidg *hidg;
	struct f_hidbulk_opts *opts;

	hidg = func_to_hidg(f);
	opts = container_of(f->fi, struct f_hidbulk_opts, func_inst);
	put_device(&hidg->dev);
	mutex_lock(&opts->lock);
	--opts->refcnt;
	mutex_unlock(&opts->lock);
}

static struct usb_function *hidbulk_alloc(struct usb_function_instance *fi)
{
	struct f_hidg *hidg;
	struct f_hidbulk_opts *opts;
	int ret;
	int i;

	/* allocate and initialize one new instance */
	hidg = kzalloc(sizeof(*hidg), GFP_KERNEL);
	if (!hidg)
		return ERR_PTR(-ENOMEM);

	opts = container_of(fi, struct f_hidbulk_opts, func_inst);

	mutex_lock(&opts->lock);

	mutex_init(&hidg->lock);
	spin_lock_init(&hidg->spinlock);
	init_waitqueue_head(&hidg->write_queue);
	init_waitqueue_head(&hidg->read_queue);
	spin_lock_init(&hidg->bulk_spinlock);
	for (i = 0; i < BULK_ENDPOINTS; i++) {
		INIT_LIST_HEAD(&hidg->bulk_reqs[i]);
		INIT_LIST_HEAD(&hidg->done_bulk_reqs[i]);
		init_waitqueue_head(&hidg->bulk_queues[i]);
	}

	device_initialize(&hidg->dev);
	hidg->dev.release = hidg_release;
	hidg->dev.class = hidg_class;
	hidg->dev.devt = MKDEV(major, opts->minor);
	ret = dev_set_name(&hidg->dev, "hidg%d", opts->minor);
	if (ret)
		goto err_put_device;

	hidg->minor = opts->minor;
	hidg->index = opts->index;
	hidg->bInterfaceSubClass = opts->subclass;
	hidg->bInterfaceProtocol = opts->protocol;
	hidg->report_length = opts->report_length;
	hidg->report_desc_length = opts->report_desc_length;
	if (opts->report_desc) {
		hidg->report_desc = kmemdup(opts->report_desc,
					    opts->report_desc_length,
					    GFP_KERNEL);
		if (!hidg->report_desc) {
			ret = -ENOMEM;
			goto err_put_device;
		}
	}

	++opts->refcnt;
	mutex_unlock(&opts->lock);

	hidg->func.name    = "hid_bulk";
	hidg->func.bind    = hidg_bind;
	hidg->func.unbind  = hidg_unbind;
	hidg->func.set_alt = hidg_set_alt;
	hidg->func.get_alt = hidg_get_alt;
	hidg->func.disable = hidg_disable;
	hidg->func.setup   = hidg_setup;
	hidg->func.free_func = hidbulk_free;

	return &hidg->func;

err_put_device:
	mutex_unlock(&opts->lock);
	put_device(&hidg->dev);
	return ERR_PTR(ret);
}

DECLARE_USB_FUNCTION_INIT(hid_bulk, hidbulk_alloc_inst, hidbulk_alloc);
MODULE_DESCRIPTION("USB HID/bulk function for NI LCI devices");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Nathan Sullivan");

