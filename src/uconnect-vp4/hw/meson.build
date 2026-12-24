# SPDX-License-Identifier: GPL-2.0-or-later
system_ss.add(when: 'CONFIG_HARMAN_CMC', if_true: files(
  'adau144x.c', 'chr_queue.c', 'cmc_ioc.c', 'omap3_core.c', 'omap3_dss.c', 'omap3_gpmc.c', 'omap3_io.c', 'omap3_mcbsp.c', 'omap3_sgx.c', 'omap3_usb.c', 'si476x.c'))
arm_ss.add(when: 'CONFIG_HARMAN_CMC', if_true: files('cmc.c'))
