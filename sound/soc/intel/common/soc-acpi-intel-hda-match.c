// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2018, Intel Corporation.

/*
 * soc-acpi-intel-hda-match.c - tables and support for HDA+ACPI enumeration.
 *
 */

#include <linux/dmi.h>
#include <sound/soc-acpi.h>
#include <sound/soc-acpi-intel-match.h>
#include "sof-function-topology-lib.h"

static const struct dmi_system_id hda_pdm1_dmic[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "FUJITSU CLIENT COMPUTING LIMITED"),
			DMI_MATCH(DMI_PRODUCT_NAME, "LIFEBOOK U7412"),
			DMI_MATCH(DMI_PRODUCT_SKU, "SK00ICPS"),
		},
	},
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "FUJITSU CLIENT COMPUTING LIMITED"),
			DMI_MATCH(DMI_PRODUCT_NAME, "LIFEBOOK E5512"),
			DMI_MATCH(DMI_BOARD_NAME, "FJNB2F4"),
		},
	},
	{ }
};

static struct snd_soc_acpi_mach intel_hda_dmic_2ch_pdm1_mach = {
	/* .id is not used in this file */
	.drv_name = "skl_hda_dsp_generic",
	.sof_tplg_filename = "sof-hda-generic-2ch-pdm1.tplg",
};

static struct snd_soc_acpi_mach *hda_dmic_pdm1_quirk(void *arg)
{
	struct snd_soc_acpi_mach *mach = arg;

	if (dmi_check_system(hda_pdm1_dmic))
		return &intel_hda_dmic_2ch_pdm1_mach;

	return mach;
}

struct snd_soc_acpi_mach snd_soc_acpi_intel_hda_machines[] = {
	{
		/* .id is not used in this file */
		.drv_name = "skl_hda_dsp_generic",
		.machine_quirk = hda_dmic_pdm1_quirk,
		.sof_tplg_filename = "sof-hda-generic", /* the tplg suffix is added at run time */
		.tplg_quirk_mask = SND_SOC_ACPI_TPLG_INTEL_DMIC_NUMBER,
		.get_function_tplg_files = sof_hda_get_tplg_files,
	},
	{},
};
EXPORT_SYMBOL_GPL(snd_soc_acpi_intel_hda_machines);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Intel Common ACPI Match module");
