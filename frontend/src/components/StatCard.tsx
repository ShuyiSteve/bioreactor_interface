import type { CSSProperties, ReactNode } from 'react'

interface StatCardProps {
  label: string
  unit: string
  accent: string
  value: number | null | undefined // latest reading (null: no data or sensor fault)
  decimals: number
  setpoint: number | undefined
  setpointDecimals: number
  tolerance: number
  range: [number, number] // set point range from the spec, drawn as the bar
  actuators?: ReactNode
  keepCase?: boolean // don't upper-case the label (pH must stay pH)
}

function pct(v: number, [lo, hi]: [number, number]) {
  return Math.min(100, Math.max(0, ((v - lo) / (hi - lo)) * 100))
}

export default function StatCard({
  label,
  unit,
  accent,
  value,
  decimals,
  setpoint,
  setpointDecimals,
  tolerance,
  range,
  actuators,
  keepCase = false,
}: StatCardProps) {
  const v = value !== null && value !== undefined && Number.isFinite(value) ? value : null
  const delta = v !== null && setpoint !== undefined ? v - setpoint : null
  const ok = delta === null || Math.abs(delta) <= tolerance
  const sign = delta === null || Math.abs(delta) < 10 ** -decimals / 2 ? '±' : delta > 0 ? '+' : '−'
  const outOfScale = v !== null && (v < range[0] || v > range[1])

  return (
    <article className="metric" style={{ '--accent': accent } as CSSProperties}>
      <header className="metric-head">
        <span className={`metric-label ${keepCase ? 'keep-case' : ''}`}>{label}</span>
        <span
          className={`metric-delta ${delta === null ? '' : ok ? 'ok' : 'warn'}`}
          title={`Tolerance ±${tolerance}${unit ? ` ${unit}` : ''}`}
        >
          {delta === null
            ? 'No data'
            : `${sign}${Math.abs(delta).toFixed(decimals)}${unit ? ` ${unit}` : ''}`}
        </span>
      </header>

      <div className="metric-value">
        <span className="metric-number">{v === null ? '—' : v.toFixed(decimals)}</span>
        {unit && <span className="metric-unit">{unit}</span>}
      </div>

      <div className="spec" aria-hidden="true">
        <div className="spec-track">
          {setpoint !== undefined && (
            <span
              className="spec-band"
              style={{
                left: `${pct(setpoint - tolerance, range)}%`,
                right: `${100 - pct(setpoint + tolerance, range)}%`,
              }}
            />
          )}
          {setpoint !== undefined && (
            <span className="spec-target" style={{ left: `${pct(setpoint, range)}%` }} />
          )}
          {v !== null && (
            <span
              className={`spec-value ${outOfScale ? 'out' : ''}`}
              style={{ left: `${pct(v, range)}%` }}
            />
          )}
        </div>
        <div className="spec-scale">
          <span>{range[0]}</span>
          <span>{range[1]}</span>
        </div>
      </div>

      <footer className="metric-foot">
        <span className="metric-sp">
          Set point{' '}
          <strong>
            {setpoint === undefined ? '—' : setpoint.toFixed(setpointDecimals)}
            {unit ? ` ${unit}` : ''}
          </strong>
        </span>
        {actuators && <span className="metric-acts">{actuators}</span>}
      </footer>
    </article>
  )
}
