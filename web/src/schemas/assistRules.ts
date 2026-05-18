// Zod schema for ACC server `assistRules.json`.
//
// Source of truth: accweb's AssistRulesJson (config.go:201-212).
// C++ mirror: AssistRulesConfig in controller/src/instance/config.hpp.
//
// Every "disable*" field is a 0/1 flag; we keep them as `number().int()`
// instead of `boolean()` because that's the on-disk wire format ACC
// expects.

import { z } from 'zod';

export const AssistRulesSchema = z.object({
  configVersion: z.number().int().default(1),
  // 0..100 — max allowed stability control assist.
  stabilityControlLevelMax: z.number().int().min(0).max(100),
  disableAutosteer: z.number().int().min(0).max(1),
  disableAutoLights: z.number().int().min(0).max(1),
  disableAutoWiper: z.number().int().min(0).max(1),
  disableAutoEngineStart: z.number().int().min(0).max(1),
  disableAutoPitLimiter: z.number().int().min(0).max(1),
  disableAutoGear: z.number().int().min(0).max(1),
  disableAutoClutch: z.number().int().min(0).max(1),
  disableIdealLine: z.number().int().min(0).max(1),
});

export type AssistRulesConfig = z.infer<typeof AssistRulesSchema>;
