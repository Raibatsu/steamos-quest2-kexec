// SPDX-License-Identifier: GPL-2.0
/*
 * Switches off the sound and compute DSPs, for a restart from SteamOS into SteamOS (q2restart). They would otherwise keep running across the jump, and the
 * memory with their firmware stays locked until TrustZone is told that they are off: the new kernel loading its firmware there would reset the headset.
 * Loaded as the very last step. Going through remoteproc instead would take down the sound drivers first, which can crash the kernel.
 */
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/module.h>

static int __init q2dspoff_init(void)
{
	int cdsp = qcom_scm_pas_shutdown(18), adsp = qcom_scm_pas_shutdown(1);

	pr_emerg("q2dspoff: compute DSP %d, sound DSP %d (0 = off)\n", cdsp, adsp);
	return 0;
}
module_init(q2dspoff_init);
MODULE_DESCRIPTION("Quest 2: switch off the DSPs before a restart");
MODULE_LICENSE("GPL");
