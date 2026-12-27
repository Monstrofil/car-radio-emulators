# SPDX-License-Identifier: GPL-2.0-or-later
system_ss.add(when: 'CONFIG_HARMAN_CMC', if_true: files(
  'adau144x.c', 'chr_queue.c', 'cmc_auth_chip.c', 'cmc_ioc.c', 'cmc_mic.c', 'cmc_usb_hub.c', 'cmc_usb_net.c', 'omap3_core.c', 'omap3_dss.c', 'omap3_gpmc.c', 'omap3_io.c', 'omap3_mcbsp.c', 'omap3_musb.c', 'omap3_sgx.c', 'omap3_usb.c', 'phone_mtp.c', 'si476x.c', 'usb_accessory_phone.c'))
arm_ss.add(when: 'CONFIG_HARMAN_CMC', if_true: files('cmc.c'))
# the same code as for the SGX544; its arithmetic must not be contracted
cmc_usse = declare_dependency(link_with: static_library('cmc-usse', files(
  'usse/decode.c', 'usse/interp.c', 'usse/program.c', 'usse/reflect.c'
), c_args: ['-ffp-contract=off', '-Wno-suggest-attribute=format', '-Wno-shadow=local'], build_by_default: false))
system_ss.add(when: 'CONFIG_HARMAN_CMC', if_true: cmc_usse)
