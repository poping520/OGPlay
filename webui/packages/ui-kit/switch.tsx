// On/off switch (theme.css `.switch`). `label` names it unless a surrounding <label> does.
export function Switch({ on, label, disabled, onChange }: { on: boolean; label?: string; disabled?: boolean; onChange: (on: boolean) => void }) {
  return <button class={`switch ${on ? 'on' : ''}`} role="switch" aria-checked={on} aria-label={label} disabled={disabled} onClick={() => onChange(!on)} />;
}
