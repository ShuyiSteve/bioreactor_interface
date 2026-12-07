import type { LogRow } from '../types'

interface DataLogProps {
  rows: LogRow[]
}

function fmt(ts: number) {
  return new Date(ts).toLocaleTimeString([], { hour12: false })
}

function fmtNum(v: number | null | undefined, decimals: number) {
  if (v === null || v === undefined || !Number.isFinite(v)) return '—'
  return v.toFixed(decimals)
}

function State({ on, kind, label }: { on: boolean; kind: string; label: string }) {
  return (
    <span className={`state ${kind} ${on ? 'on' : ''}`} title={`${label} ${on ? 'on' : 'off'}`}>
      <span className="sr-only">{on ? 'on' : 'off'}</span>
    </span>
  )
}

export default function DataLog({ rows }: DataLogProps) {
  return (
    <section className="card log-card">
      <div className="card-head">
        <h2>Data log</h2>
        <span className="card-note">Latest {rows.length} samples · stored in SQLite</span>
      </div>
      <div className="table-scroll">
        <table className="log-table">
          <thead>
            <tr>
              <th>Time</th>
              <th className="num">Temp °C</th>
              <th className="num keep-case">pH</th>
              <th className="num">RPM</th>
              <th className="center">Heater</th>
              <th className="center">Acid</th>
              <th className="center">Alkali</th>
              <th className="center">Stirrer</th>
            </tr>
          </thead>
          <tbody>
            {rows.length === 0 && (
              <tr>
                <td colSpan={8} className="empty">
                  No readings yet.
                </td>
              </tr>
            )}
            {rows.map((r) => (
              <tr key={r.ts}>
                <td className="mono">{fmt(r.ts)}</td>
                <td className="num">{fmtNum(r.temperature, 2)}</td>
                <td className="num">{fmtNum(r.ph, 2)}</td>
                <td className="num">{fmtNum(r.rpm == null ? null : Math.round(r.rpm), 0)}</td>
                <td className="center"><State on={!!r.heater} kind="heater" label="Heater" /></td>
                <td className="center"><State on={!!r.pump_acid} kind="acid" label="Acid pump" /></td>
                <td className="center"><State on={!!r.pump_alkali} kind="alkali" label="Alkali pump" /></td>
                <td className="center"><State on={!!r.stirrer} kind="stirrer" label="Stirrer" /></td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>
    </section>
  )
}
