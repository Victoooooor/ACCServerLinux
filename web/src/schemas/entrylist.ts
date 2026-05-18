// Zod schema for ACC server `entrylist.json`.
//
// Source of truth: accweb's EntrylistJson + EntrySettings + DriverSettings
// (config.go:161-187). C++ mirror: EntrylistConfig + EntrySettings +
// DriverSettings (aliased to EntryDriver) in
// controller/src/instance/config.hpp.
//
// Many fields are optional in Go (`*int`, `*string`, `omitempty`) and
// map to `.optional()` here so absent JSON keys parse cleanly.

import { z } from 'zod';

// One driver entry. `playerID` (Steam ID, prefixed with "S") is the only
// truly mandatory field — accServer.exe matches on it to bind a
// connection to a slot.
export const EntryDriverSchema = z.object({
  firstName: z.string().optional(),
  lastName: z.string().optional(),
  shortName: z.string().optional(),
  // 0=Bronze, 1=Silver, 2=Gold, 3=Platinum (ACC convention).
  driverCategory: z.number().int().min(0).max(3).optional(),
  playerID: z.string(),
  nationality: z.number().int().min(0).optional(),
});

export const EntrySchema = z.object({
  drivers: z.array(EntryDriverSchema),
  raceNumber: z.number().int().optional(),
  forcedCarModel: z.number().int().optional(),
  overrideDriverInfo: z.number().int().min(0).max(1),
  isServerAdmin: z.number().int().min(0).max(1).optional(),
  customCar: z.string().optional(),
  overrideCarModelForCustomCar: z.number().int().min(0).max(1),
  // ballast in kg, restrictor as a percentage. Both optional => default.
  ballastKg: z.number().int().optional(),
  restrictor: z.number().int().min(0).max(20).optional(),
  defaultGridPosition: z.number().int().optional(),
});

export const EntrylistSchema = z.object({
  configVersion: z.number().int().default(1),
  entries: z.array(EntrySchema),
  // 1 = lobby restricted to listed entries; 0 = public lobby.
  forceEntryList: z.number().int().min(0).max(1),
});

export type EntryDriver = z.infer<typeof EntryDriverSchema>;
export type EntryConfig = z.infer<typeof EntrySchema>;
export type EntrylistConfig = z.infer<typeof EntrylistSchema>;
