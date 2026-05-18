// Zod schema for ACC server `eventRules.json`.
//
// Source of truth: accweb's EventRulesJson (config.go:137-151).
// C++ mirror: EventRulesConfig in controller/src/instance/config.hpp.

import { z } from 'zod';

export const EventRulesSchema = z.object({
  configVersion: z.number().int().default(1),
  // 0 = average laptime, 1 = best laptime, 2 = drivers count (per ACC docs).
  qualifyStandingType: z.number().int(),
  // -1 = no pit window (sprint format). >0 enables endurance pit rules.
  pitWindowLengthSec: z.number().int().min(-1),
  // -1 = unlimited.
  driverStintTimeSec: z.number().int().min(-1),
  mandatoryPitstopCount: z.number().int().min(0),
  // -1 = unlimited.
  maxTotalDrivingTime: z.number().int().min(-1),
  maxDriversCount: z.number().int().min(1).max(4),
  isRefuellingAllowedInRace: z.boolean(),
  isRefuellingTimeFixed: z.boolean(),
  isMandatoryPitstopRefuellingRequired: z.boolean(),
  isMandatoryPitstopTyreChangeRequired: z.boolean(),
  isMandatoryPitstopSwapDriverRequired: z.boolean(),
  tyreSetCount: z.number().int().min(0),
});

export type EventRulesConfig = z.infer<typeof EventRulesSchema>;
