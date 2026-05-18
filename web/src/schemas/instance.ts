// Top-level zod schema combining all seven per-file ACC config schemas.
//
// Mirrors C++ `acc::instance::InstanceConfig` (controller/src/instance/
// config.hpp). One instance directory contains one of each file; this
// schema is the in-memory aggregate the controller's HTTP API returns
// for `GET /api/instances/:id/config` (when that endpoint lands).

import { z } from 'zod';

import { AssistRulesSchema } from './assistRules';
import { BopSchema } from './bop';
import { ConfigurationSchema } from './configuration';
import { EntrylistSchema } from './entrylist';
import { EventSchema } from './event';
import { EventRulesSchema } from './eventRules';
import { SettingsSchema } from './settings';

export const InstanceSchema = z.object({
  configuration: ConfigurationSchema,
  settings: SettingsSchema,
  event: EventSchema,
  eventRules: EventRulesSchema,
  entrylist: EntrylistSchema,
  assistRules: AssistRulesSchema,
  bop: BopSchema,
});

export type InstanceConfig = z.infer<typeof InstanceSchema>;
