// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm-4.9 SCM interface on top of the upstream qcom_scm driver, used by the
 * QSEECOM and SMCInvoke drivers carried over from the vendor kernel.
 *
 * Copyright (c) 2010-2018, The Linux Foundation. All rights reserved.
 */

#include <linux/arm-smccc.h>
#include <linux/export.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <soc/qcom/scm.h>

#define SCM_INFO_IS_CALL_AVAIL		0x1
#define SCM_INFO_GET_FEAT_VERSION	0x3

/* Owner of the call, encoded in bits 29:24 of the vendor function IDs */
#define SCM_FNID_OWNER(fn_id)		(((fn_id) >> ARM_SMCCC_OWNER_SHIFT) & \
					 ARM_SMCCC_OWNER_MASK)

/**
 * scm_call2() - Perform a secure world call
 * @fn_id:	function ID, see SCM_SIP_FNID() and SCM_QSEEOS_FNID()
 * @desc:	arguments of the call; the results are stored in @desc->ret
 *
 * Return: 0 on success, negative errno on failure.
 */
int scm_call2(u32 fn_id, struct scm_desc *desc)
{
	return qcom_scm_call_raw(SCM_FNID_OWNER(fn_id), SCM_SVC_ID(fn_id),
				 fn_id & 0xff, desc->arginfo, desc->args,
				 desc->ret);
}
EXPORT_SYMBOL_GPL(scm_call2);

/*
 * The vendor implementation did not retry busy calls in this variant. The
 * upstream SCM driver retries them, which is harmless for the callers.
 */
int scm_call2_noretry(u32 fn_id, struct scm_desc *desc)
{
	return scm_call2(fn_id, desc);
}
EXPORT_SYMBOL_GPL(scm_call2_noretry);

/*
 * The legacy, buffer based calling convention is only used by the vendor
 * drivers on firmware that is not ARMv8 SMCCC compliant, which is not the
 * case on any platform this layer is used on.
 */
int scm_call(u32 svc_id, u32 cmd_id, const void *cmd_buf, size_t cmd_len,
	     void *resp_buf, size_t resp_len)
{
	pr_warn_once("scm-compat: legacy SCM call %#x/%#x not supported\n",
		     svc_id, cmd_id);
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(scm_call);

/**
 * scm_is_call_available() - Check whether a SiP call is implemented
 * @svc_id:	service ID
 * @cmd_id:	command ID
 *
 * Return: 1 if the call is available, 0 if not, negative errno on failure.
 */
int scm_is_call_available(u32 svc_id, u32 cmd_id)
{
	struct scm_desc desc = {};
	int ret;

	desc.args[0] = SCM_SIP_FNID(svc_id, cmd_id);
	desc.arginfo = SCM_ARGS(1);

	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL),
			&desc);
	if (ret)
		return ret;

	return !!desc.ret[0];
}
EXPORT_SYMBOL_GPL(scm_is_call_available);

/**
 * scm_get_feat_version() - Query the version of a secure world feature
 * @feat:	feature ID
 *
 * Return: the feature version, 0 if the feature is not supported.
 */
int scm_get_feat_version(u32 feat)
{
	struct scm_desc desc = {};

	if (scm_is_call_available(SCM_SVC_INFO, SCM_INFO_GET_FEAT_VERSION) <= 0)
		return 0;

	desc.args[0] = feat;
	desc.arginfo = SCM_ARGS(1);

	if (scm_call2(SCM_SIP_FNID(SCM_SVC_INFO, SCM_INFO_GET_FEAT_VERSION),
		      &desc))
		return 0;

	return desc.ret[0];
}
EXPORT_SYMBOL_GPL(scm_get_feat_version);

MODULE_DESCRIPTION("msm-4.9 SCM interface compatibility layer");
MODULE_LICENSE("GPL");
