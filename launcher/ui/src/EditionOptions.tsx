import type { CSSProperties, ReactElement } from 'react';
import type { Settings } from './bridge';

export const cameraPositions = [1, 2, 3, 4, 5].map((n) => [n, String(n)] as const);

type Toggle = (props: { on: boolean; onToggle: () => void; label: string }) => ReactElement;

export function Segments<T extends string | number>({ label, value, choices, onPick }: {
  label: string;
  value: T;
  choices: readonly (readonly [T, string])[];
  onPick: (v: T) => void;
}) {
  const at = Math.max(0, choices.findIndex(([id]) => id === value));
  return (
    <div className="seg wide" role="radiogroup" aria-label={label} style={{ '--n': choices.length } as CSSProperties}>
      <span className="pill" style={{ transform: `translateX(${at * 100}%)` }} />
      {choices.map(([id, text]) => (
        <button key={String(id)} className={value === id ? 'on' : ''} role="radio" aria-checked={value === id} onClick={() => onPick(id)}>{text}</button>
      ))}
    </div>
  );
}

export type EditionProps = {
  s: Settings;
  onChange: (settings: Partial<Settings>) => void;
  toggle: Toggle;
};

type BooleanSetting = { [K in keyof Settings]-?: NonNullable<Settings[K]> extends boolean ? K : never }[keyof Settings];
export type EditionSwitch = readonly [BooleanSetting, string, string];

export function EditionSwitches({ s, onChange, toggle, switches }: EditionProps & { switches: readonly EditionSwitch[] }) {
  return switches.map(([key, title, text]) => (
    <div className="srow" key={key}>
      <div className="slabel"><b>{title}</b><span>{text}</span></div>
      {toggle({ on: Boolean(s[key]), onToggle: () => onChange({ [key]: !s[key] }), label: title })}
    </div>
  ));
}
