/*
 * vpai vendor extensions (custom attribute range).
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef VPAI_EXT_H_
#define VPAI_EXT_H_

#include <pai/drv/pai_drv.h>

/*
 * OLT, set-only, u8list: a gopon `commands` envelope (JSON) to publish, e.g.
 *   {"kind":"onu_power_off","pon":0,"onu":3}
 * vpai fills in olt/id/ts. This is a test hook for injecting physical-layer
 * events (power loss, fibre cut) into the simulated ONUs.
 */
#define VPAI_OLT_ATTR_INJECT_COMMAND (PAI_OLT_ATTR_CUSTOM_RANGE_START + 1)

/* OLT, read-only, chardata: transport description ("loopback", "kafka://..."). */
#define VPAI_OLT_ATTR_TRANSPORT (PAI_OLT_ATTR_CUSTOM_RANGE_START + 2)

#endif /* VPAI_EXT_H_ */
