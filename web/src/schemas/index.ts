// Barrel re-export for all ACC config zod schemas.
//
// Schemas mirror the seven JSON files the ACC dedicated server reads
// from its `cfg/` directory. Inferred TypeScript types live in
// `@/types`. C++ mirrors live in `controller/src/instance/config.hpp`.
//
// Import sites should pull from this index, not from the individual
// files, to keep the public surface small:
//
//   import { SettingsSchema, type SettingsConfig } from '@/schemas';
//
// (The per-file modules remain importable for tree-shaking edge cases.)

export {
  AssistRulesSchema,
  type AssistRulesConfig,
} from './assistRules';
export {
  BopEntrySchema,
  BopSchema,
  type BopConfig,
  type BopEntry,
} from './bop';
export {
  ConfigurationSchema,
  type ConfigurationConfig,
} from './configuration';
export {
  EntryDriverSchema,
  EntrySchema,
  EntrylistSchema,
  type EntryConfig,
  type EntryDriver,
  type EntrylistConfig,
} from './entrylist';
export {
  EventSchema,
  SessionSchema,
  type EventConfig,
  type SessionConfig,
} from './event';
export {
  EventRulesSchema,
  type EventRulesConfig,
} from './eventRules';
export {
  InstanceSchema,
  type InstanceConfig,
} from './instance';
export {
  SettingsSchema,
  type SettingsConfig,
} from './settings';
