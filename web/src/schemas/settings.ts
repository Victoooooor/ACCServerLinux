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
  // The three password fields use the "leave blank to keep current" pattern
  // (mirrors accweb's settings.vue and the controller-side scrubber in
  // controller/src/api/instances/dto.cpp::stripPasswordsFromResponse). The
  // controller scrubs passwords to "" on GET; the SPA shows them as empty
  // placeholders; on PUT, an empty field tells the controller to keep the
  // existing on-disk value (service.cpp::mergePasswordsFromExisting), and
  // a non-empty field overwrites. Validation MUST therefore accept "".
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
