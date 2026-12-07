import { useMemo } from 'react'
import type { SeriesPoint } from '../types'

interface TrendChartProps {
  data: SeriesPoint[]
  color: string
  unit: string
  decimals: number
  domain?: [number, number]
  reference?: number
  band?: number
}

const W = 960
const H = 300
const PAD = { top: 18, right: 20, bottom: 30, left: 44 }

function fmtValue(v: number, decimals: number) {
  return v.toFixed(decimals)
}

function fmtTime(t: number) {
  return new Date(t).toLocaleTimeString([], { hour12: false, hour: '2-digit', minute: '2-digit' })
}

export default function TrendChart({
  data,
  color,
  unit,
  decimals,
  domain,
  reference,
  band,
}: TrendChartProps) {
  const geom = useMemo(() => {
    const innerW = W - PAD.left - PAD.right
    const innerH = H - PAD.top - PAD.bottom

    let min: number
    let max: number
    if (domain) {
      ;[min, max] = domain
    } else if (data.length === 0) {
      min = 0
      max = 1
    } else {
      const values = data.map((d) => d.v)
      min = Math.min(...values)
      max = Math.max(...values)
      if (min === max) {
        min -= 1
        max += 1
      } else {
        const pad = (max - min) * 0.12
        min -= pad
        max += pad
      }
    }

    // Place points by time, so a sensor fault (rows dropped by the server) shows as a gap.
    const t0 = data.length ? data[0].ts : 0
    const span = data.length > 1 ? data[data.length - 1].ts - t0 : 0
    const x = (ts: number) => PAD.left + (span > 0 ? ((ts - t0) / span) * innerW : innerW / 2)
    const y = (v: number) => PAD.top + (1 - (v - min) / (max - min)) * innerH

    // Break the line where two points are much further apart than the usual step.
    const steps = data.slice(1).map((d, i) => d.ts - data[i].ts).sort((a, b) => a - b)
    const maxStep = steps.length ? 3 * steps[Math.floor(steps.length / 2)] : Infinity
    const segments: SeriesPoint[][] = []
    data.forEach((d, i) => {
      if (i === 0 || d.ts - data[i - 1].ts > maxStep) segments.push([])
      segments[segments.length - 1].push(d)
    })

    const base = (PAD.top + innerH).toFixed(1)
    const segLine = (s: SeriesPoint[]) =>
      s.map((d, i) => `${i === 0 ? 'M' : 'L'} ${x(d.ts).toFixed(1)} ${y(d.v).toFixed(1)}`).join(' ')
    const line = segments.map(segLine).join(' ')
    const area = segments
      .map((s) => `${segLine(s)} L ${x(s[s.length - 1].ts).toFixed(1)} ${base} L ${x(s[0].ts).toFixed(1)} ${base} Z`)
      .join(' ')

    const ticks = [0, 0.25, 0.5, 0.75, 1].map((f) => ({
      y: PAD.top + innerH * f,
      label: fmtValue(min + (max - min) * (1 - f), decimals),
    }))

    // Five evenly spaced time labels across the window.
    const timeTicks =
      span > 0
        ? [0, 0.25, 0.5, 0.75, 1].map((f) => ({ x: PAD.left + innerW * f, label: fmtTime(t0 + span * f), f }))
        : []

    const refY = reference !== undefined ? y(reference) : undefined
    const bandTop = refY !== undefined && band !== undefined ? y(reference + band) : undefined
    const bandBottom = refY !== undefined && band !== undefined ? y(reference - band) : undefined

    return { innerW, innerH, min, max, line, area, ticks, timeTicks, refY, bandTop, bandBottom, x, y }
  }, [data, domain, decimals, reference, band])

  const last = data[data.length - 1]
  const gradId = `grad-${color.replace('#', '')}`
  const lastX = last ? geom.x(last.ts) : 0
  const labelLeft = lastX > W - PAD.right - 90 // near the right edge: put the label on the left

  return (
    <div className="chart-wrap">
      <svg viewBox={`0 0 ${W} ${H}`} className="chart" role="img" aria-label="Trend chart">
        <defs>
          <linearGradient id={gradId} x1="0" y1="0" x2="0" y2="1">
            <stop offset="0%" stopColor={color} stopOpacity="0.16" />
            <stop offset="100%" stopColor={color} stopOpacity="0" />
          </linearGradient>
        </defs>

        {geom.ticks.map((t) => (
          <g key={t.y}>
            <line x1={PAD.left} x2={W - PAD.right} y1={t.y} y2={t.y} className="chart-grid" />
            <text x={PAD.left - 10} y={t.y + 4} className="chart-axis" textAnchor="end">
              {t.label}
            </text>
          </g>
        ))}

        {geom.bandTop !== undefined && geom.bandBottom !== undefined && (
          <rect
            x={PAD.left}
            y={geom.bandTop}
            width={geom.innerW}
            height={Math.max(0, geom.bandBottom - geom.bandTop)}
            fill={color}
            fillOpacity="0.09"
          />
        )}

        {geom.refY !== undefined && (
          <line x1={PAD.left} x2={W - PAD.right} y1={geom.refY} y2={geom.refY} className="chart-ref" />
        )}

        <path d={geom.area} fill={`url(#${gradId})`} />
        <path d={geom.line} fill="none" stroke={color} strokeWidth="2" strokeLinejoin="round" strokeLinecap="round" />

        {last && (
          <g>
            <circle cx={lastX} cy={geom.y(last.v)} r="5" fill={color} className="chart-dot" />
            <text
              x={labelLeft ? lastX - 12 : lastX + 12}
              y={geom.y(last.v) - 14}
              textAnchor={labelLeft ? 'end' : 'start'}
              className="chart-last"
            >
              {fmtValue(last.v, decimals)}
              {unit}
            </text>
          </g>
        )}

        {geom.timeTicks.map((t) => (
          <text
            key={t.f}
            x={t.x}
            y={H - 8}
            className="chart-axis"
            textAnchor={t.f === 0 ? 'start' : t.f === 1 ? 'end' : 'middle'}
          >
            {t.label}
          </text>
        ))}
      </svg>
      {data.length === 0 && <div className="chart-empty">Waiting for data…</div>}
    </div>
  )
}
