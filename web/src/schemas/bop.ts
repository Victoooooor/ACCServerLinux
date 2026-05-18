// Zod schema for ACC server `bop.json` (Balance of Performance).
//
// Source of truth: accweb's BopJson + BopSettings (config.go:189-199).
// C++ mirror: BopConfig + BopEntry in controller/src/instance/config.hpp.
//
// One BoP entry assigns a ballast/restrictor adjustment to a (track,
// carModel) pair. The list is interpreted by accServer as overrides
// applied at session load.

import { z } from 'zod';

export const BopEntrySchema = z.object({
  track: z.string(),
  // ACC's integer car-model identifier (e.g. 12 = Ferrari 488 GT3 EVO).
  carModel: z.number().int().min(0),
  // Ballast may be negative (allowance) per accServer spec, though most
  // setups use 0..50.
  ballastKg: z.number().int(),
  // 0..20 (intake restrictor percentage).
  restrictor: z.number().int().min(0).max(20),
});

export const BopSchema = z.object({
  configVersion: z.number().int().default(1),
  entries: z.array(BopEntrySchema),
});

export type BopEntry = z.infer<typeof BopEntrySchema>;
export type BopConfig = z.infer<typeof BopSchema>;
