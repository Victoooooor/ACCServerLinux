// Shared TypeScript types for ACC config models.
//
// All types are inferred from the zod schemas in `@/schemas` so the
// runtime validators and compile-time types can never drift. This file
// just re-exports them under shorter names (no `Config` suffix) for use
// from React components.
//
// Example:
//
//   import type { Settings, Instance } from '@/types';
//
// Add new domain types here as the backend contracts firm up.

export type {
  AssistRulesConfig as AssistRules,
  BopConfig as Bop,
  BopEntry,
  ConfigurationConfig as Configuration,
  EntryConfig as Entry,
  EntryDriver,
  EntrylistConfig as Entrylist,
  EventConfig as Event,
  EventRulesConfig as EventRules,
  InstanceConfig as Instance,
  SessionConfig as Session,
  SettingsConfig as Settings,
} from '@/schemas';
