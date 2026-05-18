// Zod schema for ACC server `event.json`.
//
// Source of truth: accweb's EventJson (config.go:119-159).
// C++ mirror: EventConfig + SessionSettings in
// controller/src/instance/config.hpp.

import { z } from 'zod';

// One race session — practice, qualifying, or race.
//
// `sessionType` is constrained to the three accServer-accepted codes
// (single-character: "P"=practice, "Q"=qualifying, "R"=race). accServer
// rejects anything else at startup.
export const SessionSchema = z.object({
  hourOfDay: z.number().int().min(0).max(23),
  // Friday=1, Saturday=2, Sunday=3 (ACC convention).
  dayOfWeekend: z.number().int().min(1).max(3),
  timeMultiplier: z.number().int().min(0).max(24),
  sessionType: z.enum(['P', 'Q', 'R']),
  sessionDurationMinutes: z.number().int().min(0),
});

export const EventSchema = z.object({
  configVersion: z.number().int().default(1),
  track: z.string(),
  preRaceWaitingTimeSeconds: z.number().int().min(0),
  sessionOverTimeSeconds: z.number().int().min(0),
  // Celsius. accServer accepts negative.
  ambientTemp: z.number().int(),
  // Optional in Go (`omitempty`). Absent means accServer derives it.
  trackTemp: z.number().int().optional(),
  cloudLevel: z.number().min(0).max(1),
  rain: z.number().min(0).max(1),
  weatherRandomness: z.number().int().min(0).max(7),
  sessions: z.array(SessionSchema),
  metaData: z.string(),
  postQualySeconds: z.number().int().min(0),
  postRaceSeconds: z.number().int().min(0),
  simracerWeatherConditions: z.number().int().min(0).max(1),
  isFixedConditionQualification: z.number().int().min(0).max(1),
});

export type SessionConfig = z.infer<typeof SessionSchema>;
export type EventConfig = z.infer<typeof EventSchema>;
