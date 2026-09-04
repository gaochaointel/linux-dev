// SPDX-License-Identifier: GPL-2.0
/*
 * TDX host user interface driver
 *
 * Copyright (C) 2025 Intel Corporation
 */

#include <linux/bitfield.h>
#include <linux/device/faux.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/sysfs.h>
#include <linux/pci.h>
#include <linux/pci-doe.h>
#include <linux/pci-ide.h>
#include <linux/pci-tsm.h>
#include <linux/tsm.h>

#include <asm/cpu_device_id.h>
#include <asm/seamldr.h>
#include <asm/tdx.h>
#include <asm/tdx_global_metadata.h>

#include "private.h"

static const struct x86_cpu_id tdx_host_ids[] = {
	X86_MATCH_FEATURE(X86_FEATURE_TDX_HOST_PLATFORM, NULL),
	{}
};
MODULE_DEVICE_TABLE(x86cpu, tdx_host_ids);

#define TDISP_FUNC_ID		GENMASK(15, 0)
#define TDISP_FUNC_ID_SEGMENT		GENMASK(23, 16)
#define TDISP_FUNC_ID_SEG_VALID		BIT(24)

static inline u32 tdisp_func_id(struct pci_dev *pdev)
{
	u32 func_id;

	func_id = FIELD_PREP(TDISP_FUNC_ID_SEGMENT, pci_domain_nr(pdev->bus));
	if (func_id)
		func_id |= TDISP_FUNC_ID_SEG_VALID;
	func_id |= FIELD_PREP(TDISP_FUNC_ID,
			      PCI_DEVID(pdev->bus->number, pdev->devfn));

	return func_id;
}

#define SPDM_CAP_HBEAT		BIT(13)
#define SPDM_CAP_KEY_UPD	BIT(14)

struct spdm_config_info_t {
	u32 vmm_spdm_cap;
	u8 spdm_session_policy;
	u8 certificate_slot_mask;
	u8 raw_bitstream_requested;
	u8 reserved[4089];
} __packed;

static_assert(sizeof(struct spdm_config_info_t) == 4096);

struct tdx_tsm_link {
	struct pci_tsm_pf0 pci;
	u32 func_id;

	u64 spdm_id;
	struct page *in_msg;
	struct page *out_msg;
	unsigned int spdm_mt_nr_pages;
	void *spdm_mt;
	unsigned int dev_info_nr_pages;
	void *dev_info;

	struct pci_ide *ide;
	struct page *stream_mt;
	unsigned int stream_id;
};

static struct tdx_tsm_link *to_tdx_tsm_link(struct pci_tsm *tsm)
{
	return container_of(tsm, struct tdx_tsm_link, pci.base_tsm);
}

struct pci_doe_header {
	u16 vendor;
	u8 type;
	u8 rsvd0;
	u32 length: 18; /* in DWORDs */
	u32 rsvd1: 14;
} __packed;

struct pci_doe_msg {
	struct pci_doe_header header;
	u8 payload[];
} __packed;

/*
 * The TDX module produces and consumes complete DOE data objects, but
 * pci_doe() takes only the payload and builds the header itself. Strip
 * the header from the request and rebuild it for the response.
 */
static int tdx_spdm_msg_exchange(struct tdx_tsm_link *tlink)
{
	struct pci_dev *pdev = tlink->pci.base_tsm.pdev;
	struct pci_doe_msg *req  = page_address(tlink->out_msg);
	struct pci_doe_msg *resp = page_address(tlink->in_msg);

	size_t req_sz		= req->header.length * sizeof(u32);
	size_t resp_sz		= PAGE_SIZE;

	size_t req_payload_sz	= req_sz  - sizeof(struct pci_doe_header);
	size_t resp_payload_sz	= resp_sz - sizeof(struct pci_doe_header);

	void *resp_payload_addr	= resp->payload;
	void *req_payload_addr	= req->payload;

	u8 type = req->header.type;

	int ret;

	ret = pci_tsm_doe_transfer(pdev, type,
				   req_payload_addr, req_payload_sz,
				   resp_payload_addr, resp_payload_sz);
	if (ret < 0) {
		pci_err(pdev, "spdm msg exchange fail %d\n", ret);
		return ret;
	}

	resp->header.vendor = PCI_VENDOR_ID_PCI_SIG;
	resp->header.type = type;
	resp->header.length = (ret + sizeof(struct pci_doe_header)) / sizeof(u32);

	return 0;
}

/*
 * When serving SEAMCALLs, the TDX module extensions work like service thread
 * pools. The number of service threads is limited per service type (or
 * "per extension" in terms of TDX). When the host issues a request via
 * SEAMCALL but the TDX module can't find an available thread, it returns
 * TDX_OPERAND_BUSY. Currently the thread number limit for the TDISP extension
 * is 1. So a mutex could work to prevent SEAMCALL busy returns.
 */
static DEFINE_MUTEX(tdx_spdm_lock);

static int tdx_spdm_xfer_handler(struct tdx_tsm_link *tlink, u64 sret,
				 u64 out_msg_sz)
{
	int ret;

	if (sret == TDX_SPDM_REQUEST) {
		ret = tdx_spdm_msg_exchange(tlink);
		if (ret < 0)
			return ret;

		return -EAGAIN;
	}

	if (sret == TDX_SUCCESS)
		return 0;

	return -EIO;
}

static int tdx_spdm_session_connect(struct tdx_tsm_link *tlink)
{
	struct spdm_config_info_t *spdm_conf;
	struct tdx_hpa_list_info info;
	u64 sret, out_msg_sz;
	int ret;

	/* create & fill SPDM configuration buffer - a single page */
	spdm_conf = kzalloc_obj(*spdm_conf);
	if (!spdm_conf)
		return -ENOMEM;

	spdm_conf->certificate_slot_mask = 0xff;

	ret = tdx_hpa_list_info_setup(&info, tlink->dev_info, tlink->dev_info_nr_pages);
	if (ret)
		goto out_free_spdm_conf;

	do {
		mutex_lock(&tdx_spdm_lock);
		sret = tdh_spdm_connect(tlink->spdm_id,
					virt_to_page(spdm_conf),
					tlink->in_msg, tlink->out_msg,
					&info, &out_msg_sz);
		mutex_unlock(&tdx_spdm_lock);
		ret = tdx_spdm_xfer_handler(tlink, sret, out_msg_sz);
	} while (ret == -EAGAIN);

	tdx_hpa_list_info_free(&info);

out_free_spdm_conf:
	kfree(spdm_conf);

	return ret;
}

static void tdx_spdm_session_disconnect(struct tdx_tsm_link *tlink)
{
	u64 sret, out_msg_sz;
	int ret;

	do {
		mutex_lock(&tdx_spdm_lock);
		sret = tdh_spdm_disconnect(tlink->spdm_id, tlink->in_msg,
					   tlink->out_msg, &out_msg_sz);
		mutex_unlock(&tdx_spdm_lock);
		ret = tdx_spdm_xfer_handler(tlink, sret, out_msg_sz);
	} while (ret == -EAGAIN);

	WARN_ON(ret);
}

static int tdx_spdm_create(struct tdx_tsm_link *tlink)
{
	const struct tdx_sys_info *tdx_sysinfo = tdx_get_sysinfo();
	struct page *in_msg_page, *out_msg_page;
	unsigned int dev_info_nr_pages;
	struct tdx_hpa_list_info info;
	unsigned int nr_pages;
	u64 spdm_id, sret;
	void *dev_info;
	void *spdm_mt;
	int ret;

	if (!tdx_sysinfo)
		return -ENXIO;

	ret = -ENOMEM;
	in_msg_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!in_msg_page)
		return ret;

	out_msg_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!out_msg_page)
		goto out_free_in_msg;

	nr_pages = tdx_sysinfo->tdx_connect.spdm_mt_page_count;
	dev_info_nr_pages = tdx_sysinfo->tdx_connect.spdm_max_dev_info_pages;

	dev_info = alloc_pages_exact(dev_info_nr_pages * PAGE_SIZE,
				     GFP_KERNEL | __GFP_ZERO);
	if (!dev_info)
		goto out_free_out_msg;

	spdm_mt = alloc_pages_exact(nr_pages * PAGE_SIZE,
				    GFP_KERNEL | __GFP_ZERO);
	if (!spdm_mt)
		goto out_free_dev_info;

	ret = tdx_hpa_list_info_setup(&info, spdm_mt, nr_pages);
	if (ret)
		goto out_free_spdm_mt;

	sret = tdh_spdm_create(tlink->func_id, &info, &spdm_id);

	tdx_hpa_list_info_free(&info);

	if (sret) {
		ret = -EIO;
		goto out_free_spdm_mt;
	}

	tlink->spdm_id = spdm_id;
	tlink->spdm_mt = spdm_mt;
	tlink->in_msg = in_msg_page;
	tlink->out_msg = out_msg_page;
	tlink->spdm_mt_nr_pages = nr_pages;
	tlink->dev_info = dev_info;
	tlink->dev_info_nr_pages = dev_info_nr_pages;
	return 0;

out_free_spdm_mt:
	free_pages_exact(spdm_mt, nr_pages * PAGE_SIZE);
out_free_dev_info:
	free_pages_exact(dev_info, dev_info_nr_pages * PAGE_SIZE);
out_free_out_msg:
	__free_page(out_msg_page);
out_free_in_msg:
	__free_page(in_msg_page);
	return ret;
}

static void tdx_spdm_delete(struct tdx_tsm_link *tlink)
{
	struct pci_dev *pdev = tlink->pci.base_tsm.pdev;
	u64 sret;

	sret = tdh_spdm_delete(tlink->spdm_id);
	if (sret) {
		/* leak the metadata pages */
		pci_err(pdev, "fail to delete spdm 0x%llx\n", sret);
		return;
	}

	__free_page(tlink->in_msg);
	__free_page(tlink->out_msg);
	free_pages_exact(tlink->spdm_mt, tlink->spdm_mt_nr_pages * PAGE_SIZE);
	free_pages_exact(tlink->dev_info, tlink->dev_info_nr_pages * PAGE_SIZE);
}

static int tdx_spdm_session_setup(struct tdx_tsm_link *tlink)
{
	int ret;

	ret = tdx_spdm_create(tlink);
	if (ret)
		return ret;

	ret = tdx_spdm_session_connect(tlink);
	if (ret)
		goto out_spdm_delete;

	return 0;

out_spdm_delete:
	tdx_spdm_delete(tlink);
	return ret;
}

static void tdx_spdm_session_teardown(struct tdx_tsm_link *tlink)
{
	tdx_spdm_session_disconnect(tlink);
	tdx_spdm_delete(tlink);
}

enum tdx_ide_stream_km_op {
	TDX_IDE_STREAM_KM_SETUP	= 0,
	TDX_IDE_STREAM_KM_STOP	= 2,
};

static int tdx_ide_stream_km(struct tdx_tsm_link *tlink,
			     enum tdx_ide_stream_km_op op)
{
	u64 sret, out_msg_sz;
	int ret;

	do {
		sret = tdh_ide_stream_km(tlink->spdm_id, tlink->stream_id, op,
					 tlink->in_msg, tlink->out_msg,
					 &out_msg_sz);
		ret = tdx_spdm_xfer_handler(tlink, sret, out_msg_sz);
	} while (ret == -EAGAIN);

	return ret;
}

static int tdx_ide_stream_key_program(struct tdx_tsm_link *tlink)
{
	return tdx_ide_stream_km(tlink, TDX_IDE_STREAM_KM_SETUP);
}

static void tdx_ide_stream_key_stop(struct tdx_tsm_link *tlink)
{
	tdx_ide_stream_km(tlink, TDX_IDE_STREAM_KM_STOP);
}

static void sel_stream_block_regs(struct pci_dev *pdev, struct pci_ide *ide,
				  struct pci_ide_regs *regs)
{
	struct pci_dev *rp = pcie_find_root_port(pdev);
	struct pci_ide_partner *setting = pci_ide_to_settings(rp, ide);

	/* only support address association for prefetchable memory */
	setting->mem_assoc = (struct pci_bus_region) { 0, -1 };
	pci_ide_stream_to_regs(rp, ide, regs);
}

#define STREAM_INFO_RP_DEVFN		GENMASK_ULL(7, 0)
#define STREAM_INFO_TYPE		BIT_ULL(8)
#define  STREAM_INFO_TYPE_LINK		0
#define  STREAM_INFO_TYPE_SEL		1

static int tdx_ide_stream_create(struct tdx_tsm_link *tlink,
				 struct pci_ide *ide)
{
	u64 stream_info, stream_ctrl, stream_id;
	struct pci_dev *pdev = tlink->pci.base_tsm.pdev;
	struct pci_dev *rp = pcie_find_root_port(pdev);
	struct pci_ide_regs regs;
	struct page *stream_mt;
	u64 sret;
	int ret;

	stream_mt = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!stream_mt)
		return -ENOMEM;

	stream_info = FIELD_PREP(STREAM_INFO_RP_DEVFN, rp->devfn);
	stream_info |= FIELD_PREP(STREAM_INFO_TYPE, STREAM_INFO_TYPE_SEL);
	/* Keep optional stream features disabled for now. */
	stream_ctrl = 0;

	sel_stream_block_regs(pdev, ide, &regs);
	if (regs.nr_addr != 1) {
		ret = -EFAULT;
		goto out_free_stream_mt;
	}

	sret = tdh_ide_stream_create(stream_info, tlink->spdm_id,
				     stream_mt, stream_ctrl,
				     regs.rid1, regs.rid2, regs.addr[0].assoc1,
				     regs.addr[0].assoc2, regs.addr[0].assoc3,
				     &stream_id);
	if (sret) {
		ret = -EIO;
		goto out_free_stream_mt;
	}

	tlink->stream_id = stream_id;
	tlink->stream_mt = stream_mt;

	return 0;

out_free_stream_mt:
	__free_page(stream_mt);

	return ret;
}

static void tdx_ide_stream_delete(struct tdx_tsm_link *tlink)
{
	struct pci_dev *pdev = tlink->pci.base_tsm.pdev;
	u64 sret;

	sret = tdh_ide_stream_block(tlink->spdm_id, tlink->stream_id);
	if (sret) {
		/* leak the metadata pages */
		pci_err(pdev, "ide stream block fail 0x%llx\n", sret);
		return;
	}

	sret = tdh_ide_stream_delete(tlink->spdm_id, tlink->stream_id);
	if (sret) {
		pci_err(pdev, "ide stream delete fail 0x%llx\n", sret);
		return;
	}

	__free_page(tlink->stream_mt);
}

static int tdx_ide_stream_setup(struct tdx_tsm_link *tlink)
{
	struct pci_dev *pdev = tlink->pci.base_tsm.pdev;
	struct pci_ide *ide;
	int ret;

	ide = pci_ide_stream_alloc(pdev);
	if (!ide)
		return -ENOMEM;

	/* Configure IDE capability for RP & get stream_id */
	ret = tdx_ide_stream_create(tlink, ide);
	if (ret)
		goto out_pci_ide_stream_free;

	ide->stream_id = tlink->stream_id;
	ret = pci_ide_stream_register(ide);
	if (ret)
		goto out_tdx_ide_stream_delete;

	/*
	 * Configure stream settings for the device. TDISP requires one
	 * stream to be the default stream, and the PCI core does not set
	 * one, so make the only stream the default.
	 */
	ide->partner[PCI_IDE_EP].default_stream = 1;
	pci_ide_stream_setup(pdev, ide);

	/* Key Programming for RP & target device, enable IDE stream for RP */
	ret = tdx_ide_stream_key_program(tlink);
	if (ret)
		goto out_pci_ide_stream_teardown;

	/* Enable IDE stream for target device */
	ret = pci_ide_stream_enable(pdev, ide);
	if (ret)
		goto out_tdx_ide_stream_key_stop;

	tlink->ide = ide;

	return 0;

out_tdx_ide_stream_key_stop:
	tdx_ide_stream_key_stop(tlink);
out_pci_ide_stream_teardown:
	pci_ide_stream_teardown(pdev, ide);
	pci_ide_stream_unregister(ide);
out_tdx_ide_stream_delete:
	tdx_ide_stream_delete(tlink);
out_pci_ide_stream_free:
	pci_ide_stream_free(ide);

	return ret;
}

static void tdx_ide_stream_teardown(struct tdx_tsm_link *tlink)
{
	struct pci_ide *ide = tlink->ide;

	pci_ide_stream_disable(ide->pdev, ide);
	tdx_ide_stream_key_stop(tlink);
	pci_ide_stream_teardown(ide->pdev, ide);
	pci_ide_stream_unregister(ide);
	tdx_ide_stream_delete(tlink);
	pci_ide_stream_free(ide);
}

static int tdx_tsm_link_connect(struct pci_dev *pdev)
{
	struct tdx_tsm_link *tlink = to_tdx_tsm_link(pdev->tsm);
	int ret;

	ret = tdx_iommu_get(pdev);
	if (ret)
		return ret;

	ret = tdx_spdm_session_setup(tlink);
	if (ret)
		goto out_iommu_put;

	ret = tdx_ide_stream_setup(tlink);
	if (ret)
		goto out_spdm_teardown;

	return 0;

out_spdm_teardown:
	tdx_spdm_session_teardown(tlink);
out_iommu_put:
	tdx_iommu_put(pdev);
	return ret;
}

static void tdx_tsm_link_disconnect(struct pci_dev *pdev)
{
	struct tdx_tsm_link *tlink = to_tdx_tsm_link(pdev->tsm);

	tdx_ide_stream_teardown(tlink);
	tdx_spdm_session_teardown(tlink);
	tdx_iommu_put(pdev);
}

static struct pci_tsm *tdx_tsm_link_pf0_probe(struct tsm_dev *tsm_dev,
					      struct pci_dev *pdev)
{
	int rc;

	struct tdx_tsm_link *tlink __free(kfree) = kzalloc_obj(*tlink);
	if (!tlink)
		return NULL;

	rc = pci_tsm_pf0_constructor(pdev, &tlink->pci, tsm_dev);
	if (rc)
		return NULL;

	tlink->func_id = tdisp_func_id(pdev);
	return &no_free_ptr(tlink)->pci.base_tsm;
}

static void tdx_tsm_link_pf0_remove(struct pci_tsm *tsm)
{
	struct tdx_tsm_link *tlink = to_tdx_tsm_link(tsm);

	pci_tsm_pf0_destructor(&tlink->pci);
	kfree(tlink);
}

static struct pci_tsm *tdx_tsm_link_fn_probe(struct tsm_dev *tsm_dev,
					     struct pci_dev *pdev)
{
	int rc;

	struct pci_tsm *pci_tsm __free(kfree) = kzalloc_obj(*pci_tsm);
	if (!pci_tsm)
		return NULL;

	rc = pci_tsm_link_constructor(pdev, pci_tsm, tsm_dev);
	if (rc)
		return NULL;

	return no_free_ptr(pci_tsm);
}

static struct pci_tsm *tdx_tsm_link_probe(struct tsm_dev *tsm_dev,
					  struct pci_dev *pdev)
{
	if (is_pci_tsm_pf0(pdev))
		return tdx_tsm_link_pf0_probe(tsm_dev, pdev);

	return tdx_tsm_link_fn_probe(tsm_dev, pdev);
}

static void tdx_tsm_link_remove(struct pci_tsm *tsm)
{
	if (is_pci_tsm_pf0(tsm->pdev)) {
		tdx_tsm_link_pf0_remove(tsm);
		return;
	}

	/* for sub-functions */
	kfree(tsm);
}

static struct pci_tsm_ops tdx_tsm_link_ops = {
	.probe = tdx_tsm_link_probe,
	.remove = tdx_tsm_link_remove,
	.connect = tdx_tsm_link_connect,
	.disconnect = tdx_tsm_link_disconnect,
};

static void unregister_link_tsm(void *link)
{
	tsm_unregister(link);
}

static int tdx_tdisp_init(struct device *dev)
{
	const struct tdx_sys_info *sysinfo = tdx_get_sysinfo();
	struct tsm_dev *link;

	if (!sysinfo || !tdx_supports_tdisp(sysinfo))
		return 0;

	link = tsm_register(dev, &tdx_tsm_link_ops);
	if (IS_ERR(link))
		return dev_err_probe(dev, PTR_ERR(link),
				     "failed to register TSM\n");

	return devm_add_action_or_reset(dev, unregister_link_tsm, link);
}

static ssize_t version_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	const struct tdx_sys_info *tdx_sysinfo = tdx_get_sysinfo();
	const struct tdx_sys_info_version *ver;
	int ret;

	if (!tdx_sysinfo)
		return -ENXIO;

	/*
	 * The version number can change during an update.
	 * Lock out updates while printing the version.
	 */
	seamldr_lock_module_update();

	ver = &tdx_sysinfo->version;
	ret = sysfs_emit(buf, TDX_VERSION_FMT "\n", ver->major_version,
						    ver->minor_version,
						    ver->update_version);
	seamldr_unlock_module_update();

	return ret;
}
static DEVICE_ATTR_RO(version);

static struct attribute *tdx_host_attrs[] = {
	&dev_attr_version.attr,
	NULL,
};

static const struct attribute_group tdx_host_group = {
	.attrs = tdx_host_attrs,
};

static ssize_t seamldr_version_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct seamldr_info info;
	int ret;

	ret = seamldr_get_info(&info);
	if (ret)
		return ret;

	return sysfs_emit(buf, TDX_VERSION_FMT "\n", info.major_version,
						     info.minor_version,
						     info.update_version);
}

static ssize_t num_remaining_updates_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	struct seamldr_info info;
	int ret;

	ret = seamldr_get_info(&info);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", info.num_remaining_updates);
}

/*
 * These attributes are intended for managing TDX module updates. Reading
 * them issues a slow, serialized P-SEAMLDR query, so keep them admin-only.
 */
static DEVICE_ATTR_ADMIN_RO(seamldr_version);
static DEVICE_ATTR_ADMIN_RO(num_remaining_updates);

static struct attribute *seamldr_attrs[] = {
	&dev_attr_seamldr_version.attr,
	&dev_attr_num_remaining_updates.attr,
	NULL,
};

static bool supports_runtime_update(void)
{
	const struct tdx_sys_info *sysinfo = tdx_get_sysinfo();

	if (!sysinfo)
		return false;

	if (!tdx_supports_runtime_update(sysinfo))
		return false;

	/*
	 * This bug makes P-SEAMLDR calls clobber the current VMCS
	 * which breaks KVM. Avoid P-SEAMLDR calls by hiding all
	 * attributes if the CPU has this bug.
	 */
	if (boot_cpu_has_bug(X86_BUG_SEAMRET_INVD_VMCS))
		return false;

	return true;
}

static umode_t seamldr_group_visible(struct kobject *kobj, struct attribute *attr, int idx)
{
	if (!supports_runtime_update())
		return 0;

	return attr->mode;
}

static const struct attribute_group seamldr_group = {
	.attrs = seamldr_attrs,
	.is_visible = seamldr_group_visible,
};

static const struct attribute_group *tdx_host_groups[] = {
	&tdx_host_group,
	&seamldr_group,
	NULL,
};

static enum fw_upload_err tdx_fw_prepare(struct fw_upload *fwl,
					 const u8 *data, u32 data_len)
{
	return FW_UPLOAD_ERR_NONE;
}

static enum fw_upload_err tdx_fw_write(struct fw_upload *fwl, const u8 *data,
				       u32 offset, u32 data_len, u32 *written)
{
	int ret;

	ret = seamldr_install_module(data, data_len);
	switch (ret) {
	case 0:
		*written = data_len;
		return FW_UPLOAD_ERR_NONE;
	default:
		return FW_UPLOAD_ERR_FW_INVALID;
	}
}

static enum fw_upload_err tdx_fw_poll_complete(struct fw_upload *fwl)
{
	/*
	 * The upload completed during tdx_fw_write().
	 * Never poll for completion.
	 */
	return FW_UPLOAD_ERR_NONE;
}

static void tdx_fw_cancel(struct fw_upload *fwl)
{
	/*
	 * TDX module updates are not cancellable.
	 * Provide a no-op callback to satisfy fw_upload_ops.
	 */
}

static const struct fw_upload_ops tdx_fw_ops = {
	.prepare	= tdx_fw_prepare,
	.write		= tdx_fw_write,
	.poll_complete	= tdx_fw_poll_complete,
	.cancel		= tdx_fw_cancel,
};

static void seamldr_deinit(void *tdx_fwl)
{
	firmware_upload_unregister(tdx_fwl);
}

static int seamldr_init(struct device *dev)
{
	struct fw_upload *tdx_fwl;

	if (!supports_runtime_update())
		return 0;

	tdx_fwl = firmware_upload_register(THIS_MODULE, dev, "tdx_module",
					   &tdx_fw_ops, NULL);
	if (IS_ERR(tdx_fwl))
		return PTR_ERR(tdx_fwl);

	return devm_add_action_or_reset(dev, seamldr_deinit, tdx_fwl);
}

static int tdx_host_probe(struct faux_device *fdev)
{
	int ret;

	ret = seamldr_init(&fdev->dev);
	if (ret)
		return ret;

	return tdx_tdisp_init(&fdev->dev);
}

static const struct faux_device_ops tdx_host_ops = {
	.probe		= tdx_host_probe,
};

static struct faux_device *fdev;

static int __init tdx_host_init(void)
{
	if (!x86_match_cpu(tdx_host_ids) || !tdx_get_sysinfo())
		return -ENODEV;

	fdev = faux_device_create_with_groups(KBUILD_MODNAME, NULL,
					      &tdx_host_ops,
					      tdx_host_groups);
	if (!fdev)
		return -ENODEV;

	return 0;
}
module_init(tdx_host_init);

static void __exit tdx_host_exit(void)
{
	faux_device_destroy(fdev);
}
module_exit(tdx_host_exit);

MODULE_DESCRIPTION("TDX Host Services");
MODULE_LICENSE("GPL");
