/* SPDX-License-Identifier: GPL-2.0-only */
/* msm-poweroff.h - shared interface between msm-poweroff and qcom-pon */

#ifndef __MSM_POWEROFF_H
#define __MSM_POWEROFF_H

/**
 * msm_poweroff_register_pon_fn - Register the PM8916 PON warm-reset callback.
 * @fn: Function to call during EDL reboot to configure PON PS_HOLD warm reset.
 *
 * Called by qcom-pon.c at probe time. msm-poweroff.c invokes it during
 * the EDL warm-reset sequence, matching lk2nd's pmic_reset_configure().
 */
void msm_poweroff_register_pon_fn(int (*fn)(void));

#endif /* __MSM_POWEROFF_H */
