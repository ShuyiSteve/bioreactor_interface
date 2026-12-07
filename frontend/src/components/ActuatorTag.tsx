interface ActuatorTagProps {
  label: string
  on: boolean
  kind: string
}

export default function ActuatorTag({ label, on, kind }: ActuatorTagProps) {
  return (
    <span className={`act ${kind} ${on ? 'on' : ''}`} title={`${label} ${on ? 'on' : 'off'}`}>
      <i aria-hidden="true" />
      {label}
    </span>
  )
}
