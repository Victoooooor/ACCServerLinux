/**
 * Big-form editor for an entire InstanceConfig (the 7 ACC JSON sections).
 *
 * Layout: tabs across the top, structured forms in each tab. The 7 ACC
 * config files map one-tab-each; the eighth tab ("General") holds the
 * instance-level metadata (name, idleTimeoutSeconds).
 *
 * Validation: each input is `register`d against the top-level zod schema
 * via react-hook-form's `Controller` for selects and direct register for
 * inputs. Number inputs are stored as numbers (`valueAsNumber`) so the
 * resolver doesn't have to coerce. Booleans-as-int (0/1) fields use a
 * Switch wired to two-way number↔boolean conversion.
 *
 * Tooltip prose intentionally mirrors the JSON-key wording used by the
 * accServer docs / accweb labels — it's the only documentation that
 * exists for these fields, and operators who already know one will read
 * the other.
 *
 * Why one giant form vs section-by-section saves: the audit-ux.md spec
 * flagged the monolithic save as a REWORK candidate. We're hewing to it
 * for now because the controller's PUT /api/instances/{id}/config takes
 * the whole envelope; per-section saves would mean N round-trips. A
 * future iteration can split this into section forms once the backend
 * exposes per-section endpoints. The "import JSON" affordance from accweb
 * is omitted in v1 — we'll port it once the form is in trunk.
 */

import { useEffect } from 'react'
import {
  Controller,
  useFieldArray,
  useForm,
  type Path,
  type UseFormReturn,
} from 'react-hook-form'
import { zodResolver } from '@hookform/resolvers/zod'
import { z } from 'zod'
import { Plus, Trash2 } from 'lucide-react'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { Button } from '@/components/ui/button'
import { Switch } from '@/components/ui/switch'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import {
  Tooltip,
  TooltipContent,
  TooltipTrigger,
} from '@/components/ui/tooltip'
import { InstanceSchema } from '@/schemas'
import { defaultInstanceConfig } from './instanceConfigDefaults'
import {
  CAR_GROUPS,
  DAYS_OF_WEEKEND,
  DRIVER_CATEGORIES,
  FORMATION_LAP_TYPES,
  QUALIFY_STANDING_TYPES,
  SESSION_TYPES,
  TRACKS,
} from '@/data'

// ---------------------------------------------------------------------------
// Form schema — wraps InstanceSchema with the API-level extras (name + idle).
// ---------------------------------------------------------------------------

const FormSchema = z.object({
  name: z.string().min(1, 'Required').max(64, 'Max 64 characters'),
  idleTimeoutSeconds: z
    .number()
    .int()
    .min(0)
    .max(604800)
    .optional(),
  // Wake-from-paused latency = lazytainer's pcap poll interval. ACC
  // client connect timeout is ~10-15s, so default 5s keeps the first
  // attempt safely inside that window. Backend caps at [1, 300].
  pollRateSeconds: z
    .number()
    .int()
    .min(1)
    .max(300)
    .optional(),
  config: InstanceSchema,
})

// Use `z.input` (not `z.infer` / `z.output`) so optional fields with `.default()`
// stay optional at the form-values level. RHF binds inputs to the *input* shape,
// not the *output* shape, and the two diverge wherever a schema applies a
// default value (`configVersion: z.number().default(1)` => optional in input,
// required in output).
export type InstanceFormValues = z.input<typeof FormSchema>

// ---------------------------------------------------------------------------
// Public component
// ---------------------------------------------------------------------------

type Props = {
  initialValues?: InstanceFormValues
  submitting?: boolean
  submitLabel?: string
  /** If true, name + idleTimeoutSeconds are read-only (Edit-config flow). */
  lockMetadata?: boolean
  onSubmit: (values: InstanceFormValues) => void | Promise<void>
}

export default function InstanceConfigForm({
  initialValues,
  submitting = false,
  submitLabel = 'Save',
  lockMetadata = false,
  onSubmit,
}: Props): React.ReactElement {
  const form = useForm<InstanceFormValues>({
    resolver: zodResolver(FormSchema),
    defaultValues:
      initialValues ?? {
        name: '',
        idleTimeoutSeconds: 1800,
        pollRateSeconds: 5,
        config: defaultInstanceConfig(),
      },
  })

  // Re-seed if the caller swaps initialValues (e.g. fetched detail finishes).
  useEffect(() => {
    if (initialValues) form.reset(initialValues)
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [initialValues])

  return (
    <form
      onSubmit={form.handleSubmit(onSubmit)}
      className="space-y-4"
      aria-label="Instance configuration form"
    >
      <Tabs defaultValue="general" className="w-full">
        <div className="overflow-x-auto">
          <TabsList>
            <TabsTrigger value="general">General</TabsTrigger>
            <TabsTrigger value="settings">Settings</TabsTrigger>
            <TabsTrigger value="configuration">Configuration</TabsTrigger>
            <TabsTrigger value="event">Event</TabsTrigger>
            <TabsTrigger value="eventRules">Event rules</TabsTrigger>
            <TabsTrigger value="entrylist">Entry list</TabsTrigger>
            <TabsTrigger value="assistRules">Assist rules</TabsTrigger>
            <TabsTrigger value="bop">BoP</TabsTrigger>
          </TabsList>
        </div>

        <TabsContent value="general">
          <GeneralTab form={form} lockMetadata={lockMetadata} />
        </TabsContent>
        <TabsContent value="settings">
          <SettingsTab form={form} />
        </TabsContent>
        <TabsContent value="configuration">
          <ConfigurationTab form={form} />
        </TabsContent>
        <TabsContent value="event">
          <EventTab form={form} />
        </TabsContent>
        <TabsContent value="eventRules">
          <EventRulesTab form={form} />
        </TabsContent>
        <TabsContent value="entrylist">
          <EntrylistTab form={form} />
        </TabsContent>
        <TabsContent value="assistRules">
          <AssistRulesTab form={form} />
        </TabsContent>
        <TabsContent value="bop">
          <BopTab form={form} />
        </TabsContent>
      </Tabs>

      <div className="flex justify-end gap-2 border-t pt-4">
        <Button type="submit" disabled={submitting}>
          {submitting ? 'Saving…' : submitLabel}
        </Button>
      </div>
    </form>
  )
}

// ---------------------------------------------------------------------------
// Field helpers — small wrappers that consolidate the label + input +
// error + tooltip pattern.
// ---------------------------------------------------------------------------

type FormType = UseFormReturn<InstanceFormValues>

function FieldHint({ children }: { children: string }) {
  return (
    <Tooltip>
      <TooltipTrigger asChild>
        <span
          className="text-muted-foreground inline-flex h-4 w-4 cursor-help items-center justify-center rounded-full border text-[10px]"
          aria-label="What's this?"
        >
          ?
        </span>
      </TooltipTrigger>
      <TooltipContent>{children}</TooltipContent>
    </Tooltip>
  )
}

function getErrorMessage(form: FormType, name: Path<InstanceFormValues>): string | undefined {
  const segments = name.split('.') as string[]
  let cursor: unknown = form.formState.errors
  for (const seg of segments) {
    if (!cursor || typeof cursor !== 'object') return undefined
    cursor = (cursor as Record<string, unknown>)[seg]
  }
  if (cursor && typeof cursor === 'object' && 'message' in cursor) {
    const m = (cursor as { message?: unknown }).message
    if (typeof m === 'string') return m
  }
  return undefined
}

function TextField({
  form,
  name,
  label,
  hint,
  disabled,
  type = 'text',
  placeholder,
  autoComplete,
  helpText,
}: {
  form: FormType
  name: Path<InstanceFormValues>
  label: string
  hint?: string
  disabled?: boolean
  type?: 'text' | 'password'
  placeholder?: string
  // Passed straight through to the underlying <input>. Use "new-password"
  // on password fields to stop browsers autofilling the user's account
  // password into instance-config inputs (see Settings tab passwords).
  autoComplete?: string
  // Persistent helper text rendered under the input. The tooltip-style
  // FieldHint hides behind a "?" affordance; helpText is for prose we
  // want visible by default (e.g. password "leave blank" mechanics).
  helpText?: string
}): React.ReactElement {
  const id = `f-${name.replace(/\./g, '-')}`
  const err = getErrorMessage(form, name)
  return (
    <div className="space-y-1.5">
      <Label htmlFor={id} className="text-xs">
        <span>{label}</span>
        {hint && <FieldHint>{hint}</FieldHint>}
      </Label>
      <Input
        id={id}
        type={type}
        placeholder={placeholder}
        disabled={disabled}
        autoComplete={autoComplete}
        aria-invalid={!!err}
        {...form.register(name)}
      />
      {helpText && (
        <p className="text-muted-foreground text-[11px] leading-snug">
          {helpText}
        </p>
      )}
      {err && (
        <p role="alert" className="text-destructive text-xs">
          {err}
        </p>
      )}
    </div>
  )
}

function NumberField({
  form,
  name,
  label,
  hint,
  min,
  max,
  step,
  disabled,
}: {
  form: FormType
  name: Path<InstanceFormValues>
  label: string
  hint?: string
  min?: number
  max?: number
  step?: number
  disabled?: boolean
}): React.ReactElement {
  const id = `f-${name.replace(/\./g, '-')}`
  const err = getErrorMessage(form, name)
  return (
    <div className="space-y-1.5">
      <Label htmlFor={id} className="text-xs">
        <span>{label}</span>
        {hint && <FieldHint>{hint}</FieldHint>}
      </Label>
      <Input
        id={id}
        type="number"
        min={min}
        max={max}
        step={step ?? 1}
        disabled={disabled}
        aria-invalid={!!err}
        // setValueAs (not valueAsNumber) so an empty input becomes
        // `undefined` rather than NaN — required for optional zod
        // number fields (e.g. event.trackTemp, entry.ballastKg).
        {...form.register(name, {
          setValueAs: (v: unknown) => {
            if (v === '' || v === null || v === undefined) return undefined
            const n = typeof v === 'number' ? v : Number(v)
            return Number.isNaN(n) ? undefined : n
          },
        })}
      />
      {err && (
        <p role="alert" className="text-destructive text-xs">
          {err}
        </p>
      )}
    </div>
  )
}

function IntBoolField({
  form,
  name,
  label,
  hint,
}: {
  form: FormType
  name: Path<InstanceFormValues>
  label: string
  hint?: string
}): React.ReactElement {
  const id = `f-${name.replace(/\./g, '-')}`
  return (
    <Controller
      control={form.control}
      name={name}
      render={({ field }) => (
        <div className="flex items-center justify-between gap-3 py-1">
          <Label htmlFor={id} className="text-xs">
            <span>{label}</span>
            {hint && <FieldHint>{hint}</FieldHint>}
          </Label>
          <Switch
            id={id}
            checked={Number(field.value) === 1}
            onCheckedChange={(c) => field.onChange(c ? 1 : 0)}
          />
        </div>
      )}
    />
  )
}

function BoolField({
  form,
  name,
  label,
  hint,
}: {
  form: FormType
  name: Path<InstanceFormValues>
  label: string
  hint?: string
}): React.ReactElement {
  const id = `f-${name.replace(/\./g, '-')}`
  return (
    <Controller
      control={form.control}
      name={name}
      render={({ field }) => (
        <div className="flex items-center justify-between gap-3 py-1">
          <Label htmlFor={id} className="text-xs">
            <span>{label}</span>
            {hint && <FieldHint>{hint}</FieldHint>}
          </Label>
          <Switch
            id={id}
            checked={!!field.value}
            onCheckedChange={(c) => field.onChange(c)}
          />
        </div>
      )}
    />
  )
}

function SelectField({
  form,
  name,
  label,
  options,
  hint,
  numeric = false,
}: {
  form: FormType
  name: Path<InstanceFormValues>
  label: string
  options: ReadonlyArray<{ value: string | number; label: string }>
  hint?: string
  numeric?: boolean
}): React.ReactElement {
  const id = `f-${name.replace(/\./g, '-')}`
  return (
    <div className="space-y-1.5">
      <Label htmlFor={id} className="text-xs">
        <span>{label}</span>
        {hint && <FieldHint>{hint}</FieldHint>}
      </Label>
      <Controller
        control={form.control}
        name={name}
        render={({ field }) => (
          <Select
            value={field.value === undefined || field.value === null ? '' : String(field.value)}
            onValueChange={(v) => field.onChange(numeric ? Number(v) : v)}
          >
            <SelectTrigger id={id} className="w-full">
              <SelectValue />
            </SelectTrigger>
            <SelectContent>
              {options.map((opt) => (
                <SelectItem key={String(opt.value)} value={String(opt.value)}>
                  {opt.label}
                </SelectItem>
              ))}
            </SelectContent>
          </Select>
        )}
      />
    </div>
  )
}

// ---------------------------------------------------------------------------
// Tab bodies
// ---------------------------------------------------------------------------

function GeneralTab({ form, lockMetadata }: { form: FormType; lockMetadata: boolean }) {
  return (
    <div className="grid gap-4 pt-4 md:grid-cols-2">
      <TextField
        form={form}
        name="name"
        label="Instance name"
        hint="Human-readable name shown on the dashboard. Must be unique."
        disabled={lockMetadata}
      />
      <NumberField
        form={form}
        name="idleTimeoutSeconds"
        label="Idle timeout (seconds)"
        hint="Pause the container after this many seconds of inactivity. 0 disables auto-pause. Default 1800 (30 min)."
        min={0}
        max={604800}
        disabled={lockMetadata}
      />
      <NumberField
        form={form}
        name="pollRateSeconds"
        label="Wake poll interval (seconds)"
        hint="How often the sidecar samples packet counters; also the upper bound on wake-from-paused latency. ACC's client connect timeout is ~10-15s — keep this ≤ 8s so the first connect attempt succeeds. Range 1-300."
        min={1}
        max={300}
        disabled={lockMetadata}
      />
    </div>
  )
}

function SettingsTab({ form }: { form: FormType }) {
  return (
    <div className="space-y-6 pt-4">
      <section className="grid gap-4 md:grid-cols-2">
        <TextField
          form={form}
          name="config.settings.serverName"
          label="Server name"
          hint="Visible in the public lobby."
        />
        <SelectField
          form={form}
          name="config.settings.carGroup"
          label="Car group"
          options={CAR_GROUPS}
          hint="Restricts entrants to a single GT class, or FreeForAll for mixed grids."
        />
        {/*
         * Password fields use the "leave blank to keep current" pattern.
         * Background:
         *   * The controller scrubs all three passwords to "" before
         *     returning a config (audit-security.md F4 — viewers were
         *     previously able to recover the ACC admin password from
         *     GET /api/instances/{id}). See
         *     controller/src/api/instances/dto.cpp::stripPasswordsFromResponse.
         *   * On PUT, the controller back-fills any empty password field
         *     with the existing on-disk value
         *     (controller/src/api/instances/service.cpp::mergePasswordsFromExisting).
         *   * The frontend therefore submits "" to mean "do not change",
         *     and the user types a new value to overwrite.
         *
         * autoComplete="new-password" stops the browser autofilling the
         * operator's own account password into an instance config field.
         */}
        <TextField
          form={form}
          name="config.settings.password"
          label="Server password"
          type="password"
          autoComplete="new-password"
          placeholder="Leave blank to keep current"
          hint="Required to join when set."
          helpText="Empty submits to backend as ‘keep current’."
        />
        <TextField
          form={form}
          name="config.settings.adminPassword"
          label="Admin password"
          type="password"
          autoComplete="new-password"
          placeholder="Leave blank to keep current"
          hint="Allows in-game admin commands."
          helpText="Empty submits to backend as ‘keep current’."
        />
        <TextField
          form={form}
          name="config.settings.spectatorPassword"
          label="Spectator password"
          type="password"
          autoComplete="new-password"
          placeholder="Leave blank to keep current"
          hint="Spectators bypass car-slot limits."
          helpText="Empty submits to backend as ‘keep current’."
        />
        <TextField
          form={form}
          name="config.settings.centralEntryListPath"
          label="Central entry-list path"
          hint="Optional: server-side shared entrylist (controller-relative)."
        />
      </section>
      <section className="grid gap-4 md:grid-cols-3">
        <NumberField
          form={form}
          name="config.settings.maxCarSlots"
          label="Max car slots"
          min={1}
          max={82}
          hint="Hard ceiling: ACC supports 82."
        />
        <NumberField
          form={form}
          name="config.settings.trackMedalsRequirement"
          label="Track medals required"
          min={0}
          max={3}
          hint="0 = none, 3 = three medals on the chosen track."
        />
        <NumberField
          form={form}
          name="config.settings.safetyRatingRequirement"
          label="Safety rating (SR) required"
          min={-1}
          max={99}
          hint="-1 disables the gate."
        />
        <NumberField
          form={form}
          name="config.settings.racecraftRatingRequirement"
          label="Racecraft rating (RC) required"
          min={-1}
          max={99}
          hint="-1 disables the gate."
        />
        <SelectField
          form={form}
          name="config.settings.formationLapType"
          label="Formation lap type"
          options={FORMATION_LAP_TYPES}
          numeric
        />
      </section>
      <section className="grid gap-2 md:grid-cols-2">
        <IntBoolField
          form={form}
          name="config.settings.shortFormationLap"
          label="Short formation lap"
        />
        <IntBoolField
          form={form}
          name="config.settings.isRaceLocked"
          label="Lock race (no joining after start)"
        />
        <IntBoolField
          form={form}
          name="config.settings.allowAutoDQ"
          label="Allow auto-DQ"
        />
        <IntBoolField
          form={form}
          name="config.settings.dumpLeaderboards"
          label="Dump leaderboards to disk"
        />
        <IntBoolField
          form={form}
          name="config.settings.dumpEntryList"
          label="Dump entry list to disk"
        />
        <IntBoolField
          form={form}
          name="config.settings.randomizeTrackWhenEmpty"
          label="Randomize track when empty"
        />
        <IntBoolField
          form={form}
          name="config.settings.ignorePrematureDisconnects"
          label="Ignore premature disconnects"
        />
      </section>
    </div>
  )
}

function ConfigurationTab({ form }: { form: FormType }) {
  // Ports are NOT exposed as form inputs: the controller's allocator
  // picks a unique (udp, tcp) pair at create time, and the backend
  // overwrites `config.configuration.udpPort`/`tcpPort` on every
  // create + every config update (see InstanceService::create and
  // ::updateConfig in controller/src/api/instances/service.cpp).
  // The actual assigned ports are visible read-only on the instance
  // detail page and the dashboard.
  return (
    <div className="grid gap-4 pt-4 md:grid-cols-2">
      <NumberField
        form={form}
        name="config.configuration.maxConnections"
        label="Max connections"
        min={1}
        max={120}
      />
      <TextField
        form={form}
        name="config.configuration.publicIP"
        label="Public IP (optional)"
        hint="Leave blank to auto-detect."
      />
      <IntBoolField
        form={form}
        name="config.configuration.registerToLobby"
        label="Register with public lobby"
      />
      <IntBoolField
        form={form}
        name="config.configuration.lanDiscovery"
        label="LAN discovery broadcast"
      />
    </div>
  )
}

function EventTab({ form }: { form: FormType }) {
  const sessions = useFieldArray({
    control: form.control,
    name: 'config.event.sessions',
  })

  const addSessions = (
    pattern: ReadonlyArray<{ sessionType: 'P' | 'Q' | 'R'; sessionDurationMinutes: number }>,
  ) => {
    for (const p of pattern) {
      sessions.append({
        hourOfDay: 14,
        dayOfWeekend: 2,
        timeMultiplier: 1,
        sessionType: p.sessionType,
        sessionDurationMinutes: p.sessionDurationMinutes,
      })
    }
  }

  return (
    <div className="space-y-6 pt-4">
      <section className="grid gap-4 md:grid-cols-2">
        <SelectField
          form={form}
          name="config.event.track"
          label="Track"
          options={TRACKS}
          hint="accServer track key."
        />
        <NumberField
          form={form}
          name="config.event.preRaceWaitingTimeSeconds"
          label="Pre-race wait (s)"
          min={0}
        />
        <NumberField
          form={form}
          name="config.event.sessionOverTimeSeconds"
          label="Session over time (s)"
          min={0}
        />
        <NumberField
          form={form}
          name="config.event.ambientTemp"
          label="Ambient temperature (°C)"
          hint="ACC accepts negative values."
        />
        <NumberField
          form={form}
          name="config.event.trackTemp"
          label="Track temperature (°C, optional)"
          hint="Leave blank to let accServer derive from ambient."
        />
        <NumberField
          form={form}
          name="config.event.cloudLevel"
          label="Cloud level"
          min={0}
          max={1}
          step={0.05}
        />
        <NumberField
          form={form}
          name="config.event.rain"
          label="Rain"
          min={0}
          max={1}
          step={0.05}
        />
        <NumberField
          form={form}
          name="config.event.weatherRandomness"
          label="Weather randomness"
          min={0}
          max={7}
        />
        <NumberField
          form={form}
          name="config.event.postQualySeconds"
          label="Post-qualy seconds"
          min={0}
        />
        <NumberField
          form={form}
          name="config.event.postRaceSeconds"
          label="Post-race seconds"
          min={0}
        />
        <IntBoolField
          form={form}
          name="config.event.simracerWeatherConditions"
          label="Simracer weather conditions"
        />
        <IntBoolField
          form={form}
          name="config.event.isFixedConditionQualification"
          label="Fixed conditions for qualifying"
        />
      </section>

      <section className="space-y-3">
        <div className="flex items-center justify-between">
          <h3 className="text-sm font-medium">Sessions</h3>
          <div className="flex gap-1">
            <Button
              type="button"
              size="sm"
              variant="outline"
              onClick={() =>
                addSessions([
                  { sessionType: 'P', sessionDurationMinutes: 10 },
                ])
              }
            >
              <Plus className="size-3.5" />
              Add session
            </Button>
            <Button
              type="button"
              size="sm"
              variant="outline"
              onClick={() =>
                addSessions([
                  { sessionType: 'Q', sessionDurationMinutes: 10 },
                  { sessionType: 'R', sessionDurationMinutes: 20 },
                ])
              }
            >
              + Q / R
            </Button>
            <Button
              type="button"
              size="sm"
              variant="outline"
              onClick={() =>
                addSessions([
                  { sessionType: 'P', sessionDurationMinutes: 15 },
                  { sessionType: 'Q', sessionDurationMinutes: 10 },
                  { sessionType: 'R', sessionDurationMinutes: 25 },
                ])
              }
            >
              + P / Q / R
            </Button>
          </div>
        </div>
        {sessions.fields.length === 0 ? (
          <p className="text-muted-foreground text-xs">
            No sessions yet. Add at least one before saving.
          </p>
        ) : (
          <div className="space-y-2">
            {sessions.fields.map((field, idx) => (
              <div
                key={field.id}
                className="grid items-end gap-3 rounded-md border p-3 md:grid-cols-6"
              >
                <SelectField
                  form={form}
                  name={`config.event.sessions.${idx}.sessionType` as Path<InstanceFormValues>}
                  label="Type"
                  options={SESSION_TYPES}
                />
                <NumberField
                  form={form}
                  name={`config.event.sessions.${idx}.hourOfDay` as Path<InstanceFormValues>}
                  label="Hour"
                  min={0}
                  max={23}
                />
                <SelectField
                  form={form}
                  name={`config.event.sessions.${idx}.dayOfWeekend` as Path<InstanceFormValues>}
                  label="Day"
                  options={DAYS_OF_WEEKEND}
                  numeric
                />
                <NumberField
                  form={form}
                  name={
                    `config.event.sessions.${idx}.sessionDurationMinutes` as Path<InstanceFormValues>
                  }
                  label="Duration (min)"
                  min={0}
                />
                <NumberField
                  form={form}
                  name={`config.event.sessions.${idx}.timeMultiplier` as Path<InstanceFormValues>}
                  label="Time multiplier"
                  min={0}
                  max={24}
                />
                <div className="flex justify-end">
                  <Button
                    type="button"
                    variant="ghost"
                    size="icon-sm"
                    aria-label="Remove session"
                    onClick={() => sessions.remove(idx)}
                  >
                    <Trash2 className="size-4" />
                  </Button>
                </div>
              </div>
            ))}
          </div>
        )}
      </section>

      <section>
        <TextField
          form={form}
          name="config.event.metaData"
          label="Metadata (free text)"
        />
      </section>
    </div>
  )
}

function EventRulesTab({ form }: { form: FormType }) {
  return (
    <div className="space-y-6 pt-4">
      <section className="grid gap-4 md:grid-cols-3">
        <SelectField
          form={form}
          name="config.eventRules.qualifyStandingType"
          label="Qualify standing"
          options={QUALIFY_STANDING_TYPES}
          numeric
        />
        <NumberField
          form={form}
          name="config.eventRules.pitWindowLengthSec"
          label="Pit window length (s)"
          min={-1}
          hint="-1 = no pit window (sprint format)."
        />
        <NumberField
          form={form}
          name="config.eventRules.driverStintTimeSec"
          label="Driver stint time (s)"
          min={-1}
          hint="-1 = unlimited."
        />
        <NumberField
          form={form}
          name="config.eventRules.mandatoryPitstopCount"
          label="Mandatory pitstop count"
          min={0}
        />
        <NumberField
          form={form}
          name="config.eventRules.maxTotalDrivingTime"
          label="Max total driving time (s)"
          min={-1}
          hint="-1 = unlimited."
        />
        <NumberField
          form={form}
          name="config.eventRules.maxDriversCount"
          label="Max drivers per car"
          min={1}
          max={4}
        />
        <NumberField
          form={form}
          name="config.eventRules.tyreSetCount"
          label="Tyre set count"
          min={0}
        />
      </section>
      <section className="grid gap-2 md:grid-cols-2">
        <BoolField
          form={form}
          name="config.eventRules.isRefuellingAllowedInRace"
          label="Refuelling allowed in race"
        />
        <BoolField
          form={form}
          name="config.eventRules.isRefuellingTimeFixed"
          label="Refuelling time fixed"
        />
        <BoolField
          form={form}
          name="config.eventRules.isMandatoryPitstopRefuellingRequired"
          label="Mandatory pitstop: refuelling required"
        />
        <BoolField
          form={form}
          name="config.eventRules.isMandatoryPitstopTyreChangeRequired"
          label="Mandatory pitstop: tyre change required"
        />
        <BoolField
          form={form}
          name="config.eventRules.isMandatoryPitstopSwapDriverRequired"
          label="Mandatory pitstop: driver swap required"
        />
      </section>
    </div>
  )
}

function EntrylistTab({ form }: { form: FormType }) {
  const entries = useFieldArray({
    control: form.control,
    name: 'config.entrylist.entries',
  })

  return (
    <div className="space-y-4 pt-4">
      <section className="grid gap-4 md:grid-cols-2">
        <IntBoolField
          form={form}
          name="config.entrylist.forceEntryList"
          label="Force entry list (lobby restricted to listed entries)"
        />
      </section>
      <div className="flex items-center justify-between">
        <h3 className="text-sm font-medium">Entries</h3>
        <Button
          type="button"
          size="sm"
          variant="outline"
          onClick={() =>
            entries.append({
              drivers: [{ playerID: 'S' }],
              raceNumber: undefined,
              forcedCarModel: undefined,
              overrideDriverInfo: 0,
              isServerAdmin: 0,
              customCar: undefined,
              overrideCarModelForCustomCar: 0,
              ballastKg: undefined,
              restrictor: undefined,
              defaultGridPosition: undefined,
            })
          }
        >
          <Plus className="size-3.5" />
          Add entry
        </Button>
      </div>
      {entries.fields.length === 0 ? (
        <p className="text-muted-foreground text-xs">
          No entries — server accepts the lobby's matchmaker for car assignment.
        </p>
      ) : (
        <div className="space-y-3">
          {entries.fields.map((field, idx) => (
            <EntryEditor
              key={field.id}
              form={form}
              index={idx}
              onRemove={() => entries.remove(idx)}
            />
          ))}
        </div>
      )}
    </div>
  )
}

function EntryEditor({
  form,
  index,
  onRemove,
}: {
  form: FormType
  index: number
  onRemove: () => void
}) {
  const driversArr = useFieldArray({
    control: form.control,
    name: `config.entrylist.entries.${index}.drivers` as const,
  })

  return (
    <div className="space-y-3 rounded-md border p-3">
      <div className="grid gap-3 md:grid-cols-4">
        <NumberField
          form={form}
          name={`config.entrylist.entries.${index}.raceNumber` as Path<InstanceFormValues>}
          label="Race number"
          min={0}
        />
        <NumberField
          form={form}
          name={`config.entrylist.entries.${index}.forcedCarModel` as Path<InstanceFormValues>}
          label="Forced car model (id)"
          min={0}
        />
        <NumberField
          form={form}
          name={`config.entrylist.entries.${index}.ballastKg` as Path<InstanceFormValues>}
          label="Ballast (kg)"
        />
        <NumberField
          form={form}
          name={`config.entrylist.entries.${index}.restrictor` as Path<InstanceFormValues>}
          label="Restrictor (%)"
          min={0}
          max={20}
        />
        <NumberField
          form={form}
          name={
            `config.entrylist.entries.${index}.defaultGridPosition` as Path<InstanceFormValues>
          }
          label="Default grid position"
        />
        <TextField
          form={form}
          name={`config.entrylist.entries.${index}.customCar` as Path<InstanceFormValues>}
          label="Custom car file"
        />
      </div>
      <div className="grid gap-2 md:grid-cols-3">
        <IntBoolField
          form={form}
          name={
            `config.entrylist.entries.${index}.overrideDriverInfo` as Path<InstanceFormValues>
          }
          label="Override driver info"
        />
        <IntBoolField
          form={form}
          name={`config.entrylist.entries.${index}.isServerAdmin` as Path<InstanceFormValues>}
          label="Server admin"
        />
        <IntBoolField
          form={form}
          name={
            `config.entrylist.entries.${index}.overrideCarModelForCustomCar` as Path<InstanceFormValues>
          }
          label="Override car model for custom car"
        />
      </div>
      <div className="space-y-2">
        <div className="flex items-center justify-between">
          <h4 className="text-xs font-medium uppercase tracking-wide">Drivers</h4>
          <Button
            type="button"
            size="xs"
            variant="outline"
            onClick={() => driversArr.append({ playerID: 'S' })}
          >
            <Plus className="size-3" />
            Add driver
          </Button>
        </div>
        {driversArr.fields.map((d, dIdx) => (
          <div
            key={d.id}
            className="grid items-end gap-2 rounded border bg-muted/30 p-2 md:grid-cols-6"
          >
            <TextField
              form={form}
              name={
                `config.entrylist.entries.${index}.drivers.${dIdx}.firstName` as Path<InstanceFormValues>
              }
              label="First"
            />
            <TextField
              form={form}
              name={
                `config.entrylist.entries.${index}.drivers.${dIdx}.lastName` as Path<InstanceFormValues>
              }
              label="Last"
            />
            <TextField
              form={form}
              name={
                `config.entrylist.entries.${index}.drivers.${dIdx}.shortName` as Path<InstanceFormValues>
              }
              label="Short"
            />
            <TextField
              form={form}
              name={
                `config.entrylist.entries.${index}.drivers.${dIdx}.playerID` as Path<InstanceFormValues>
              }
              label="Player ID"
              hint="Steam ID prefixed with S (e.g. S76561198000000000)."
            />
            <SelectField
              form={form}
              name={
                `config.entrylist.entries.${index}.drivers.${dIdx}.driverCategory` as Path<InstanceFormValues>
              }
              label="Category"
              options={DRIVER_CATEGORIES}
              numeric
            />
            <div className="flex justify-end">
              <Button
                type="button"
                size="icon-sm"
                variant="ghost"
                aria-label="Remove driver"
                onClick={() => driversArr.remove(dIdx)}
              >
                <Trash2 className="size-4" />
              </Button>
            </div>
          </div>
        ))}
      </div>
      <div className="flex justify-end">
        <Button
          type="button"
          variant="ghost"
          size="sm"
          aria-label="Remove entry"
          onClick={onRemove}
        >
          <Trash2 className="size-4" />
          Remove entry
        </Button>
      </div>
    </div>
  )
}

function AssistRulesTab({ form }: { form: FormType }) {
  return (
    <div className="space-y-6 pt-4">
      <NumberField
        form={form}
        name="config.assistRules.stabilityControlLevelMax"
        label="Stability control max (%)"
        min={0}
        max={100}
      />
      <div className="grid gap-2 md:grid-cols-2">
        <IntBoolField form={form} name="config.assistRules.disableAutosteer" label="Disable autosteer" />
        <IntBoolField form={form} name="config.assistRules.disableAutoLights" label="Disable auto lights" />
        <IntBoolField form={form} name="config.assistRules.disableAutoWiper" label="Disable auto wiper" />
        <IntBoolField
          form={form}
          name="config.assistRules.disableAutoEngineStart"
          label="Disable auto engine start"
        />
        <IntBoolField
          form={form}
          name="config.assistRules.disableAutoPitLimiter"
          label="Disable auto pit limiter"
        />
        <IntBoolField form={form} name="config.assistRules.disableAutoGear" label="Disable auto gear" />
        <IntBoolField form={form} name="config.assistRules.disableAutoClutch" label="Disable auto clutch" />
        <IntBoolField form={form} name="config.assistRules.disableIdealLine" label="Disable ideal line" />
      </div>
    </div>
  )
}

function BopTab({ form }: { form: FormType }) {
  const entries = useFieldArray({
    control: form.control,
    name: 'config.bop.entries',
  })
  return (
    <div className="space-y-3 pt-4">
      <div className="flex items-center justify-between">
        <h3 className="text-sm font-medium">BoP entries</h3>
        <Button
          type="button"
          size="sm"
          variant="outline"
          onClick={() =>
            entries.append({ track: 'monza', carModel: 0, ballastKg: 0, restrictor: 0 })
          }
        >
          <Plus className="size-3.5" />
          Add entry
        </Button>
      </div>
      {entries.fields.length === 0 ? (
        <p className="text-muted-foreground text-xs">
          No BoP overrides. accServer applies standard balance at session load.
        </p>
      ) : (
        <div className="space-y-2">
          {entries.fields.map((field, idx) => (
            <div
              key={field.id}
              className="grid items-end gap-3 rounded-md border p-3 md:grid-cols-5"
            >
              <SelectField
                form={form}
                name={`config.bop.entries.${idx}.track` as Path<InstanceFormValues>}
                label="Track"
                options={TRACKS}
              />
              <NumberField
                form={form}
                name={`config.bop.entries.${idx}.carModel` as Path<InstanceFormValues>}
                label="Car model (id)"
                min={0}
              />
              <NumberField
                form={form}
                name={`config.bop.entries.${idx}.ballastKg` as Path<InstanceFormValues>}
                label="Ballast (kg)"
              />
              <NumberField
                form={form}
                name={`config.bop.entries.${idx}.restrictor` as Path<InstanceFormValues>}
                label="Restrictor (%)"
                min={0}
                max={20}
              />
              <div className="flex justify-end">
                <Button
                  type="button"
                  variant="ghost"
                  size="icon-sm"
                  aria-label="Remove entry"
                  onClick={() => entries.remove(idx)}
                >
                  <Trash2 className="size-4" />
                </Button>
              </div>
            </div>
          ))}
        </div>
      )}
    </div>
  )
}
