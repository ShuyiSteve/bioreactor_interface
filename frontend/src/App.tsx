import { useEffect, useRef, useState } from 'react'
import type { CSSProperties } from 'react'
import { api } from './api'
import type {
  ControlState,
  EventRow,
  LogRow,
  Param,
  SeriesPoint,
  Status,
} from './types'
import { COLORS } from './theme'
import StatCard from './components/StatCard'
import ActuatorTag from './components/ActuatorTag'
import TrendChart from './components/TrendChart'
import SetpointPanel from './components/SetpointPanel'
import ControlPanel from './components/ControlPanel'
import DataLog from './components/DataLog'

const PARAM_META: Record<
  Param,
  {
    label: string
    color: string
    chartUnit: string
    unit: string
    decimals: number
    domain: [number, number]
    band: number
  }
> = {
  temp: { label: 'Temperature', color: COLORS.temp, chartUnit: ' °C', unit: '°C', decimals: 1, domain: [18, 38], band: 0.5 },
  ph: { label: 'pH', color: COLORS.ph, chartUnit: '', unit: '', decimals: 2, domain: [3, 7], band: 0.2 },
  rpm: { label: 'Stirring speed', color: COLORS.rpm, chartUnit: ' RPM', unit: 'RPM', decimals: 0, domain: [0, 1600], band: 20 },
}

const RANGES = ['5m', '15m', '1h', '6h'] as const

// Alarm strings from nano_controller, in plain words for the banner.
const ALARM_TEXT: Record<string, string> = {
  over_temp: 'Over-temperature (40 °C trip)',
  temp_sensor_fault: 'Temperature sensor fault',
  heater_pwm_fault: 'Heater PWM fault',
  stall: 'Stirrer stall',
  ph_probe_fault: 'pH probe fault',
  ph_dose_limit: 'pH dose limit reached',
}

const SOURCE_TEXT: Record<string, string> = {
  dashboard: 'Dashboard',
  potentiometer: 'Knob',
  default: 'Defaults',
}

function usePoll<T>(
  fn: () => Promise<T>,
  intervalMs: number,
  deps: ReadonlyArray<unknown>,
): { value: T | null; error: string | null } {
  const [value, setValue] = useState<T | null>(null)
  const [error, setError] = useState<string | null>(null)
  const fnRef = useRef(fn)
  useEffect(() => {
    fnRef.current = fn
  })
  useEffect(() => {
    let active = true
    const run = async () => {
      try {
        const v = await fnRef.current()
        if (active) {
          setValue(v)
          setError(null)
        }
      } catch (e) {
        if (active) setError(e instanceof Error ? e.message : String(e))
      }
    }
    run()
    const id = setInterval(run, intervalMs)
    return () => {
      active = false
      clearInterval(id)
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [intervalMs, ...deps])
  return { value, error }
}

function fmtClock(ts: number | string) {
  return new Date(ts).toLocaleTimeString([], { hour12: false })
}

export default function App() {
  const [param, setParam] = useState<Param>('temp')
  const [range, setRange] = useState<string>('15m')
  const [busy, setBusy] = useState(false)

  const statusRes = usePoll(() => api.status(), 2000, [])
  const seriesRes = usePoll(() => api.readings(param, range, 140), 4000, [param, range])
  const logRes = usePoll(() => api.log(120), 8000, [])
  const eventsRes = usePoll(() => api.events(30), 8000, [])

  const status: Status | null = statusRes.value
  const series: SeriesPoint[] = seriesRes.value?.series ?? []
  const log: LogRow[] = logRes.value ?? []
  const events: EventRow[] = eventsRes.value ?? []
  const error = statusRes.error ?? seriesRes.error

  const latest = status?.latest ?? null
  const setpoints = status?.setpoints
  const control: ControlState | undefined = status?.control
  const online = status?.device.online ?? false
  const alarms = status?.telemetry.alarms ?? []
  const spSource = status?.telemetry.sp_source

  const meta = PARAM_META[param]
  const reference = setpoints ? setpoints[param] : undefined

  const applySetpoints = async (next: { temp: number; ph: number; rpm: number }) => {
    setBusy(true)
    try {
      await api.setpoints(next)
    } finally {
      setBusy(false)
    }
  }

  const toggleControl = async (key: keyof ControlState, value: boolean) => {
    setBusy(true)
    try {
      await api.control({ [key]: value ? 1 : 0 })
    } finally {
      setBusy(false)
    }
  }

  const changeMode = async (mode: 'auto' | 'manual') => {
    setBusy(true)
    try {
      await api.setpoints({ mode })
    } finally {
      setBusy(false)
    }
  }

  const lastSeen = status?.device.lastSeen ? fmtClock(status.device.lastSeen) : null
  const link = !status ? 'wait' : online ? 'live' : 'off'

  return (
    <div className="app">
      <header className="topbar">
        <div className="topbar-inner">
          <div className="brand">
            <span className="brand-mark" aria-hidden="true" />
            <span className="brand-name">Bioreactor</span>
            <span className="brand-sub">Team 8</span>
          </div>
          <div className="status">
            {spSource && (
              <span className="status-item">
                Set points <strong>{SOURCE_TEXT[spSource] ?? spSource}</strong>
              </span>
            )}
            {setpoints && (
              <span className="status-item">
                Mode <strong>{setpoints.mode === 'auto' ? 'Auto' : 'Manual'}</strong>
              </span>
            )}
            {lastSeen && <span className="status-item mono">{lastSeen}</span>}
            <span className={`link link-${link}`} role="status">
              <i aria-hidden="true" />
              {link === 'wait' ? 'Connecting' : link === 'live' ? 'Live' : 'Offline'}
            </span>
          </div>
        </div>
      </header>

      <main className="page">
        {(alarms.length > 0 || (status && !online) || error) && (
          <div className="notices">
            {alarms.length > 0 && (
              <div className="notice danger" role="alert">
                <strong>{alarms.length === 1 ? 'Alarm' : `${alarms.length} alarms`}</strong>
                <span>{alarms.map((a) => ALARM_TEXT[a] ?? a).join(' · ')}</span>
              </div>
            )}
            {status && !online && (
              <div className="notice warn" role="status">
                <strong>Device offline</strong>
                <span>
                  The Nano keeps controlling with its last set points; changes sent now will not be
                  confirmed.
                </span>
              </div>
            )}
            {error && (
              <div className="notice danger">
                <strong>Server unreachable</strong>
                <span>{error}</span>
              </div>
            )}
          </div>
        )}

        <section className="metrics" aria-label="Live readings">
          <StatCard
            label="Temperature"
            unit="°C"
            accent={COLORS.temp}
            value={latest?.temperature}
            decimals={1}
            setpoint={setpoints?.temp}
            setpointDecimals={1}
            tolerance={0.5}
            range={[25, 35]}
            actuators={<ActuatorTag label="Heater" on={!!control?.heater} kind="heater" />}
          />
          <StatCard
            label="pH"
            keepCase
            unit=""
            accent={COLORS.ph}
            value={latest?.ph}
            decimals={2}
            setpoint={setpoints?.ph}
            setpointDecimals={1}
            tolerance={0.2}
            range={[3, 7]}
            actuators={
              <>
                <ActuatorTag label="Acid" on={!!control?.pump_acid} kind="acid" />
                <ActuatorTag label="Alkali" on={!!control?.pump_alkali} kind="alkali" />
              </>
            }
          />
          <StatCard
            label="Stirring speed"
            unit="RPM"
            accent={COLORS.rpm}
            value={latest?.rpm == null ? null : Math.round(latest.rpm)}
            decimals={0}
            setpoint={setpoints?.rpm}
            setpointDecimals={0}
            tolerance={20}
            range={[500, 1500]}
            actuators={<ActuatorTag label="Stirrer" on={!!control?.stirrer} kind="stirrer" />}
          />
        </section>

        <div className="columns">
          <div className="col-main">
            <section className="card chart-card">
              <div className="chart-head">
                <div className="tabs" role="tablist" aria-label="Quantity">
                  {(Object.keys(PARAM_META) as Param[]).map((p) => (
                    <button
                      key={p}
                      type="button"
                      role="tab"
                      aria-selected={p === param}
                      className={`tab ${p === param ? 'active' : ''}`}
                      style={{ '--tab': PARAM_META[p].color } as CSSProperties}
                      onClick={() => setParam(p)}
                    >
                      {PARAM_META[p].label}
                    </button>
                  ))}
                </div>
                <div className="segmented" role="group" aria-label="Time range">
                  {RANGES.map((r) => (
                    <button
                      key={r}
                      type="button"
                      aria-pressed={r === range}
                      className={r === range ? 'active' : ''}
                      onClick={() => setRange(r)}
                    >
                      {r}
                    </button>
                  ))}
                </div>
              </div>
              <TrendChart
                data={series}
                color={meta.color}
                unit={meta.chartUnit}
                decimals={meta.decimals}
                domain={meta.domain}
                reference={reference}
                band={meta.band}
              />
              <div className="chart-legend" style={{ '--accent': meta.color } as CSSProperties}>
                <span className="lg-line">Measured</span>
                <span className="lg-ref">Set point</span>
                <span className="lg-band">
                  Tolerance ±{meta.band}
                  {meta.unit ? ` ${meta.unit}` : ''}
                </span>
              </div>
            </section>

            <DataLog rows={log} />
          </div>

          <aside className="col-side">
            {setpoints && (
              <SetpointPanel
                setpoints={setpoints}
                command={status?.setpointCommand ?? null}
                busy={busy}
                onApply={applySetpoints}
              />
            )}
            {control && setpoints && (
              <ControlPanel
                control={control}
                mode={setpoints.mode}
                busy={busy}
                onToggle={toggleControl}
                onModeChange={changeMode}
              />
            )}

            <section className="card">
              <div className="card-head">
                <h2>Activity</h2>
                <span className="card-note">Recent events</span>
              </div>
              <ul className="events">
                {events.length === 0 && <li className="empty">No events yet.</li>}
                {events.map((ev) => (
                  <li key={`${ev.ts}-${ev.message}`} className={`event ${ev.level}`}>
                    <i aria-hidden="true" />
                    <span className="event-time mono">{fmtClock(ev.ts)}</span>
                    <span className="event-msg">{ev.message}</span>
                  </li>
                ))}
              </ul>
            </section>
          </aside>
        </div>
      </main>
    </div>
  )
}
