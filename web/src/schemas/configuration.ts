// Zod schema for ACC server `configuration.json`.
//
// Source of truth: accweb's ConfigurationJson (config.go:87-95).
// C++ mirror: ConfigurationConfig in controller/src/instance/config.hpp.

import { z } from 'zod';

export const ConfigurationSchema = z.object({
  configVersion: z.number().int().default(1),
  udpPort: z.number().int().min(1).max(65535),
  tcpPort: z.number().int().min(1).max(65535),
  maxConnections: z.number().int().min(1),
  // 0 = LAN-only, 1 = register with the public lobby.
  registerToLobby: z.number().int().min(0).max(1),
  // 0 = off, 1 = announce on LAN broadcast.
  lanDiscovery: z.number().int().min(0).max(1),
  publicIP: z.string(),
});

export type ConfigurationConfig = z.infer<typeof ConfigurationSchema>;
