/**
 * Default-config factory for InstanceConfigForm. Kept in its own file
 * (not next to the component) so the component module remains
 * "exports-only-components" for react-refresh / Vite HMR.
 *
 * Values mirror accServer's "blank install" defaults plus controller
 * defaults from `controller/src/instance/config.hpp`. Mutate freely —
 * the function returns a fresh object on every call.
 */

import type { InstanceConfig } from '@/schemas'

export function defaultInstanceConfig(): InstanceConfig {
  return {
    configuration: {
      configVersion: 1,
      udpPort: 9231,
      tcpPort: 9232,
      maxConnections: 30,
      registerToLobby: 1,
      lanDiscovery: 0,
      publicIP: '',
    },
    settings: {
      configVersion: 1,
      serverName: 'ACC Server',
      password: '',
      adminPassword: '',
      spectatorPassword: '',
      trackMedalsRequirement: 0,
      safetyRatingRequirement: -1,
      racecraftRatingRequirement: -1,
      // 0 because accServer.exe under Wine emits a fatal-tagged ERR
      // and stops serving when this is non-zero. Backend default also 0.
      ignorePrematureDisconnects: 0,
      dumpLeaderboards: 0,
      isRaceLocked: 1,
      randomizeTrackWhenEmpty: 0,
      maxCarSlots: 30,
      centralEntryListPath: '',
      shortFormationLap: 0,
      allowAutoDQ: 0,
      dumpEntryList: 0,
      formationLapType: 3,
      carGroup: 'FreeForAll',
    },
    event: {
      configVersion: 1,
      track: 'monza',
      preRaceWaitingTimeSeconds: 80,
      sessionOverTimeSeconds: 120,
      ambientTemp: 26,
      trackTemp: undefined,
      cloudLevel: 0.3,
      rain: 0,
      weatherRandomness: 1,
      sessions: [
        {
          hourOfDay: 13,
          dayOfWeekend: 1,
          timeMultiplier: 1,
          sessionType: 'P',
          sessionDurationMinutes: 10,
        },
        {
          hourOfDay: 15,
          dayOfWeekend: 2,
          timeMultiplier: 1,
          sessionType: 'Q',
          sessionDurationMinutes: 10,
        },
        {
          hourOfDay: 17,
          dayOfWeekend: 3,
          timeMultiplier: 1,
          sessionType: 'R',
          sessionDurationMinutes: 20,
        },
      ],
      metaData: '',
      postQualySeconds: 5,
      postRaceSeconds: 15,
      simracerWeatherConditions: 0,
      isFixedConditionQualification: 0,
    },
    eventRules: {
      configVersion: 1,
      qualifyStandingType: 1,
      pitWindowLengthSec: -1,
      driverStintTimeSec: -1,
      mandatoryPitstopCount: 0,
      maxTotalDrivingTime: -1,
      maxDriversCount: 1,
      isRefuellingAllowedInRace: true,
      isRefuellingTimeFixed: false,
      isMandatoryPitstopRefuellingRequired: false,
      isMandatoryPitstopTyreChangeRequired: false,
      isMandatoryPitstopSwapDriverRequired: false,
      tyreSetCount: 50,
    },
    entrylist: {
      configVersion: 1,
      entries: [],
      forceEntryList: 0,
    },
    assistRules: {
      configVersion: 1,
      stabilityControlLevelMax: 100,
      disableAutosteer: 0,
      disableAutoLights: 0,
      disableAutoWiper: 0,
      disableAutoEngineStart: 0,
      disableAutoPitLimiter: 0,
      disableAutoGear: 0,
      disableAutoClutch: 0,
      disableIdealLine: 0,
    },
    bop: {
      configVersion: 1,
      entries: [],
    },
  }
}
