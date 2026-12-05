import { useEffect, useState } from 'react';
import { api, onEvent, type State } from './bridge';

// Settings > Graphics > Upscaling: Off and FSR4 (HelixSR's, which MHForever doesn't ship: the player's PC fetches it).
export const upscalers = [
  { value: 0, label: 'Off' },
  { value: 2, label: 'FSR4' },
] as const;

export const upscalerHelp = [
  'Off — the 3D renders at the display resolution.',
  'FSR4 — HelixSR\'s FSR 4.1.2 Lite network, for any Vulkan GPU.',
];

// A saved mode from before (1 DLSS, 3 FSR4 Full, 4 FSR3) is FSR4 now, as in the game.
export const shownUpscaler = (mode: number) => (mode === 0 ? 0 : 2);

type Progress = { percent: number; text: string };

// An install keeps running when the settings page closes: its progress lives here, not in the component.
let installing: Progress | null = null;
const watchers = new Set<() => void>();
onEvent((e) => {
  if (e.type === 'helixsrProgress') installing = { percent: e.percent, text: e.text };
  else if (e.type === 'helixsrDone' || e.type === 'helixsrFailed') installing = null;
  else return;
  watchers.forEach((w) => w());
});

// FSR4's install (with HelixSR's license accepted first), shown under the Upscaling choice while FSR4 is chosen and
// missing, or being installed.
export function HelixSrInstall({ state, mode, onState, say }: {
  state: State;
  mode: number;
  onState: (s: State) => void;
  say: (text: string) => void;
}) {
  const [progress, setProgress] = useState<Progress | null>(installing);
  const [asking, setAsking] = useState(false);
  useEffect(() => {
    const watch = () => setProgress(installing);
    watchers.add(watch);
    const off = onEvent((e) => {
      if (e.type === 'helixsrDone') say('HelixSR installed');
      else if (e.type === 'helixsrFailed') say(e.message);
    });
    return () => { watchers.delete(watch); off(); };
  }, [say]);

  const h = state.helixsr;
  const missing = mode !== 0 && !h?.fsr4;
  if (!progress && !missing) return null;
  const run = (what: 'install' | 'cancel') => api.mhf_helixsr(what).then((r) => {
    onState(r.state);
    if (r.error) say(r.error);
    else if (what !== 'cancel') installing = progress ?? { percent: 0, text: 'starting' };
    setProgress(installing);
  });

  if (progress) {
    return (
      <div className="srow" style={{ flexDirection: 'column', alignItems: 'stretch', gap: 10 }}>
        <div className="slabel">
          <b>Installing HelixSR… {Math.round(progress.percent)}%</b>
          <span className="path">{progress.text}</span>
        </div>
        <div className="progress" aria-hidden="true"><div style={{ width: `${Math.round(progress.percent)}%` }} /></div>
        <div className="row-actions">
          <button className="ghost mid" onClick={() => run('cancel')}>Cancel</button>
        </div>
      </div>
    );
  }
  if (!h?.installable) {
    return (
      <div className="srow">
        <div className="slabel">
          <b>FSR4 is not installed</b>
          <span className="prose">This copy of MHForever has no HelixSR installer (tools/install-helixsr).</span>
        </div>
      </div>
    );
  }
  return (
    <div className="srow" style={{ flexDirection: 'column', alignItems: 'stretch', gap: 10 }}>
      <div className="slabel">
        <b>FSR4 is not installed</b>
        <span className="prose">MHForever downloads HelixSR (about 280 MB) and keeps its FSR4 (40 MB). A minute or two.</span>
        {asking && (
          <>
            <span className="prose">Installing means you accept HelixSR's Freeware License:</span>
            <span className="path">https://github.com/lonewolf0622/HelixSR</span>
          </>
        )}
      </div>
      <div className="row-actions">
        {!asking && <button className="ghost mid" onClick={() => setAsking(true)}>Install…</button>}
        {asking && (
          <>
            <button className="ghost mid" onClick={() => { setAsking(false); run('install'); }}>Accept and install</button>
            <button className="ghost mid" onClick={() => setAsking(false)}>Not now</button>
          </>
        )}
      </div>
    </div>
  );
}
