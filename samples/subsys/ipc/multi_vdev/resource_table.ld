/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Place the resource table template in the image, where a remoteproc host
 * that loads the ELF file finds it by section name. At run time the
 * table is copied to the zephyr,ipc_rsc_table region.
 */
SECTION_PROLOGUE(.resource_table,,)
{
	KEEP(*(.resource_table*))
} GROUP_LINK_IN(ROMABLE_REGION)
