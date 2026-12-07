import { useState } from 'react'
import type { CSSProperties } from 'react'
import type { Setpoints, Status } from '../types'
import { COLORS } from '../theme'

interface SetpointPanelProps {
  setpoints: Setpoints
  command: Status['setpointCommand']
  busy: boolean
  onApply: (next: { temp: number; ph: number; rpm: number }) => void | Promise<void>
}

const CONTROLS = [
  { key: 'temp', label: 'Temperature', unit: '°C', min: 25, max: 35, step: 0.5, color: COLORS.temp },
  { key: 'ph', label: 'pH', unit: '', min: 3, max: 7, step: 0.1, color: COLORS.ph },
  { key: 'rpm', label: 'Stirring speed', unit: 'RPM', min: 500, max: 1500, step: 20, color: COLORS.rpm },
] as const

const ACK_TEXT = {
  pending: { text: 'Sent, waiting for the device to confirm…', tone: 'muted' },
  confirmed: { text: 'Confirmed by the device', tone: 'ok' },
  rejected: { text: 'Rejected by the device (out of range). Showing the values it kept.', tone: 'warn' },
  timeout: { text: 'No confirmation from the device within 5 s. Check the link.', tone: 'warn' },
} as const

type Key = (typeof CONTROLS)[number]['key']

export default function SetpointPanel({ setpoints, command, busy, onApply }: SetpointPanelProps) {
  const [draft, setDraft] = useState<Record<Key, number>>({
    temp: setpoints.temp,
    ph: setpoints.ph,
    rpm: setpoints.rpm,
  })

  // When the server's set points change (an ack, the knob), reset the draft to
  // them. Done during render, React's pattern for state derived from props.
  const [synced, setSynced] = useState(setpoints)
  if (synced.temp !== setpoints.temp || synced.ph !== setpoints.ph || synced.rpm !== setpoints.rpm) {
    setSynced(setpoints)
    setDraft({ temp: setpoints.temp, ph: setpoints.ph, rpm: setpoints.rpm })
  }

  const dirty =
    draft.temp !== setpoints.temp ||
    draft.ph !== setpoints.ph ||
    draft.rpm !== setpoints.rpm

  return (
    <section className="card">
      <div className="card-head">
        <h2>Set points</h2>
        <span className="card-note">Clamped to the spec ranges</span>
      </div>

      <div className="sp-list">
        {CONTROLS.map((c) => {
          const value = draft[c.key]
          const pct = Math.min(100, Math.max(0, ((value - c.min) / (c.max - c.min)) * 100))
          const changed = value !== setpoints[c.key]
          return (
            <div className="sp-row" key={c.key} style={{ '--accent': c.color } as CSSProperties}>
              <div className="sp-top">
                <label className="sp-name" htmlFor={`sp-${c.key}`}>
                  <i aria-hidden="true" />
                  {c.label}
                </label>
                <input
                  id={`sp-${c.key}`}
                  className={`sp-input ${changed ? 'changed' : ''}`}
                  type="number"
                  value={value}
                  min={c.min}
                  max={c.max}
                  step={c.step}
                  onChange={(e) => {
                    const n = Number(e.target.value)
                    if (Number.isFinite(n)) setDraft((d) => ({ ...d, [c.key]: n }))
                  }}
                />
                <span className="sp-unit">{c.unit}</span>
              </div>
              <input
                className="sp-slider"
                type="range"
                aria-label={`${c.label} set point`}
                style={{ '--fill': `${pct}%` } as CSSProperties}
                min={c.min}
                max={c.max}
                step={c.step}
                value={value}
                onChange={(e) => setDraft((d) => ({ ...d, [c.key]: Number(e.target.value) }))}
              />
              <div className="sp-scale">
                <span>{c.min}</span>
                <span>{c.max}</span>
              </div>
            </div>
          )
        })}
      </div>

      {command && (
        <p className={`ack ack-${ACK_TEXT[command.status].tone}`} role="status">
          <i aria-hidden="true" />
          {ACK_TEXT[command.status].text}
        </p>
      )}

      <div className="card-actions">
        <button
          type="button"
          className="btn primary"
          disabled={!dirty || busy}
          onClick={() => onApply({ ...draft })}
        >
          {busy ? 'Applying…' : 'Apply set points'}
        </button>
        <button
          type="button"
          className="btn ghost"
          disabled={!dirty || busy}
          onClick={() => setDraft({ temp: setpoints.temp, ph: setpoints.ph, rpm: setpoints.rpm })}
        >
          Reset
        </button>
      </div>
    </section>
  )
}
