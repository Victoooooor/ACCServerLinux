/**
 * Canonical reference tables for ACC config dropdowns.
 *
 * Ports of accweb's `public/src/data/{tracks,cars,nationalities}.js`,
 * trimmed to the values the form editors need. accServer matches these
 * exact strings/IDs, so do NOT translate the values — only the labels.
 */

export type TrackOption = {
  /** accServer track key as written to event.json `track`. */
  value: string
  label: string
}

export const TRACKS: readonly TrackOption[] = [
  { value: 'barcelona', label: 'Barcelona' },
  { value: 'brands_hatch', label: 'Brands Hatch' },
  { value: 'cota', label: 'COTA (Circuit of the Americas)' },
  { value: 'donington', label: 'Donington' },
  { value: 'hungaroring', label: 'Hungaroring' },
  { value: 'imola', label: 'Imola' },
  { value: 'indianapolis', label: 'Indianapolis' },
  { value: 'kyalami', label: 'Kyalami' },
  { value: 'laguna_seca', label: 'Laguna Seca' },
  { value: 'misano', label: 'Misano' },
  { value: 'monza', label: 'Monza' },
  { value: 'mount_panorama', label: 'Mount Panorama (Bathurst)' },
  { value: 'nurburgring', label: 'Nürburgring GP' },
  { value: 'nurburgring_24h', label: 'Nürburgring 24h' },
  { value: 'oulton_park', label: 'Oulton Park' },
  { value: 'paul_ricard', label: 'Paul Ricard' },
  { value: 'red_bull_ring', label: 'Red Bull Ring' },
  { value: 'silverstone', label: 'Silverstone' },
  { value: 'snetterton', label: 'Snetterton' },
  { value: 'spa', label: 'Spa-Francorchamps' },
  { value: 'suzuka', label: 'Suzuka' },
  { value: 'valencia', label: 'Valencia' },
  { value: 'watkins_glen', label: 'Watkins Glen' },
  { value: 'zandvoort', label: 'Zandvoort' },
  { value: 'zolder', label: 'Zolder' },
]

export type CarGroupOption = {
  value: string
  label: string
}

/** carGroup values accepted by settings.json. */
export const CAR_GROUPS: readonly CarGroupOption[] = [
  { value: 'FreeForAll', label: 'Free For All' },
  { value: 'GT2', label: 'GT2' },
  { value: 'GT3', label: 'GT3' },
  { value: 'GT4', label: 'GT4' },
  { value: 'GTC', label: 'GTC' },
  { value: 'TCX', label: 'TCX' },
]

/** formationLapType values accepted by settings.json. */
export const FORMATION_LAP_TYPES: ReadonlyArray<{ value: number; label: string }> = [
  { value: 0, label: 'Old formation lap' },
  { value: 1, label: 'Old short formation lap' },
  { value: 2, label: 'Short formation lap' },
  { value: 3, label: 'Free / single-file (default)' },
]

/** Driver category for entrylist driver editor. */
export const DRIVER_CATEGORIES: ReadonlyArray<{ value: number; label: string }> = [
  { value: 0, label: 'Bronze' },
  { value: 1, label: 'Silver' },
  { value: 2, label: 'Gold' },
  { value: 3, label: 'Platinum' },
]

export const SESSION_TYPES = [
  { value: 'P', label: 'Practice' },
  { value: 'Q', label: 'Qualifying' },
  { value: 'R', label: 'Race' },
] as const

export const DAYS_OF_WEEKEND = [
  { value: 1, label: 'Friday' },
  { value: 2, label: 'Saturday' },
  { value: 3, label: 'Sunday' },
] as const

export const QUALIFY_STANDING_TYPES = [
  { value: 0, label: 'Average laptime' },
  { value: 1, label: 'Best laptime' },
  { value: 2, label: 'Drivers count' },
] as const
