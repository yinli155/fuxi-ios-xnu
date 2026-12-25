/*
 * acpi.h of ath12k includes this even without CONFIG_ACPI (then its own functions are empty
 * inlines). The phone has no ACPI; LinuxKPI's header pulls in ACPICA, which has no platform
 * header for this target. Nothing of ACPI is needed, so nothing is declared.
 */
#ifndef _LX12_LINUX_ACPI_H
#define _LX12_LINUX_ACPI_H

#include <linux/types.h>

#endif
