// Zod schema for ACC server `settings.json`.
//
// Source of truth: accweb's `internal/pkg/instance/config.go` SettingsJson
// (lines 97-117 of upstream config.go). C++ mirror in
// `controller/src/instance/config.hpp` :: SettingsConfig.
//
// Field names must match the JSON keys 1:1 because accServer.exe reads
// them by name. Do not rename.

import { z } from 'zod';

export const SettingsSchema = z.object({
  configVersion: z.number().int().default(1),
  serverName: z.string(),
  password: z.string(),
  adminPassword: z.string(),
  spectatorPassword: z.string(),
  trackMedalsRequirement: z.number().int(),
  // -1 disables the rating gate entirely.
  safetyRatingRequirement: z.number().int().min(-1).max(99),
  racecraftRatingRequirement: z.number().int().min(-1).max(99),
  ignorePrematureDisconnects: z.number().int(),
  dumpLeaderboards: z.number().int(),
  isRaceLocked: z.number().int(),
  randomizeTrackWhenEmpty: z.number().int(),
  maxCarSlots: z.number().int().min(1).max(82),
  centralEntryListPath: z.string(),
  shortFormationLap: z.number().int(),
  allowAutoDQ: z.number().int(),
  dumpEntryList: z.number().int(),
  // 0 = old, 1 = old short, 2 = short formation, 3 = single-file (default).
  formationLapType: z.number().int(),
  carGroup: z.string(),
});

export type SettingsConfig = z.infer<typeof SettingsSchema>;
