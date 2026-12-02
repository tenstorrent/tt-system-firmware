/*
 * Copyright (c) 2024 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef NOC_INIT_H_INCLUDED
#define NOC_INIT_H_INCLUDED

#include <stdint.h>

#define NO_BAD_GDDR UINT8_MAX

/* Start of NOC translated coord region for GDDRs.
 * GDDR_LOGICAL_X .. GDDR_LOGICAL_X + 1 (2 columns)
 * GDDR_LOGICAL_Y .. GDDR_LOGICAL_Y + 11 (12 rows)
 */
#define GDDR_LOGICAL_X 17
#define GDDR_LOGICAL_Y 12

/* Where NOC translation puts a GDDR instance when bad_gddr (or NO_BAD_GDDR) is the bad one:
 * X = GDDR_LOGICAL_X + col, Y = GDDR_LOGICAL_Y + 3 * slot to GDDR_LOGICAL_Y + 3 * slot + 2. Rows
 * within a slot are in port order for GDDR 0-3 and reverse port order for GDDR 4-7. No hardware
 * access, so it can be used before translation is programmed.
 */
void GetGddrTranslatedSlot(uint8_t bad_gddr, uint8_t gddr_inst, uint8_t *col, uint8_t *slot);

/* Disabled GDDR instance per harvesting, or NO_BAD_GDDR. NOC translation is built around
 * this info. (We're limited to only one bad GDDR.)
 */
uint8_t GetBadGddr(void);

int32_t set_tensix_enable(bool enable);

int NocInit(void);
void NocInitSingleTile(uint8_t noc0_x, uint8_t noc0_y);
void InitNocTranslation(unsigned int pcie_instance, uint16_t bad_tensix_cols, uint8_t bad_gddr,
			uint16_t skip_eth);
int InitNocTranslationFromHarvesting(void);
void ProgramNocTranslationSingleTile(uint8_t noc0_x, uint8_t noc0_y);
void ClearNocTranslation(void);
void DisableArcNocTranslation(void);
void EnableArcNocTranslation(void);
void RestoreArcNocTranslation(void);
bool IsNocTranslationEnabled(void);
void NocLogicalToPhysical(uint8_t logical_x, uint8_t logical_y, uint8_t *phys_x, uint8_t *phys_y);
/* NOC 0 coordinates to the translated ones ARC uses to reach the tile (its NOC_ID_LOGICAL). */
void NocPhysicalToLogical(uint8_t noc0_x, uint8_t noc0_y, uint8_t *logical_x, uint8_t *logical_y);
void SetSingleTileClockGate(uint8_t noc0_x, uint8_t noc0_y, bool gate);

/* Returns NOC 0 coordinates of an enabled, unharvested tensix core.
 * It's guaranteed to be the same core until translation is enabled, disabled or modified.
 */
void GetEnabledTensix(uint8_t *x, uint8_t *y);

#endif
