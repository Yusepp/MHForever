import { useEffect, useState } from 'react';
import { api, onEvent, type State } from './bridge';

// Settings > Graphics > Upscaling, in this order: Off, DLSS and FSR4 (both HelixSR's, which MHForever doesn't ship:
// the player's PC fetches them, and builds DLSS).
export const upscalers = [
  { value: 0, label: 'Off' },
  { value: 1, label: 'DLSS' },
  { value: 2, label: 'FSR4' },
] as const;

export const upscalerHelp = [
  'Off — the 3D renders at the display resolution.',
  'DLSS — NVIDIA\'s DLSS network run by HelixSR. Best image at low render scales.',
  'FSR4 — HelixSR\'s FSR 4.1.2 Lite network, for any Vulkan GPU. Lighter than DLSS.',
];

// HelixSR's upscalers on Windows: not yet (the Linux bridge loads them).
export const helixsrOnly = (state: State, mode: number) => state.platform === 'windows' && (mode === 1 || mode === 2);

// By GPU vendor: DLSS on NVIDIA only, FSR4 on every GPU. The game applies the same rule and runs a saved mode outside
// it as FSR4 (a saved 3 or 4, FSR4 Full and FSR3 before, too).
export const upscalerOffered = (state: State, mode: number) =>
  !helixsrOnly(state, mode) && (mode === 1 ? state.gpuVendor === 'nvidia' : mode === 0 || mode === 2);
export const shownUpscaler = (state: State, mode: number) =>
  upscalerOffered(state, mode) ? mode : helixsrOnly(state, 2) ? 0 : 2;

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

// What DLSS or FSR4 needs and its install (with the licenses accepted first), shown under the Upscaling choice
// while the chosen one is missing or being installed.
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
  const dlss = mode === 1;
  const missing = dlss ? !h?.dlss : mode === 2 && !h?.fsr4;
  if (!progress && !missing) return null;
  const run = (what: 'dlss' | 'lite' | 'cancel') => api.mhf_helixsr(what).then((r) => {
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
          <b>{dlss ? 'DLSS' : 'FSR4'} is not installed</b>
          <span className="prose">This copy of MHForever has no HelixSR installer (tools/install-helixsr.sh, Linux only).</span>
        </div>
      </div>
    );
  }
  return (
    <div className="srow" style={{ flexDirection: 'column', alignItems: 'stretch', gap: 10 }}>
      <div className="slabel">
        <b>{dlss ? 'DLSS' : 'FSR4'} is not installed</b>
        <span className="prose">
          {dlss
            ? 'MHForever downloads HelixSR (about 280 MB) and NVIDIA\'s DLSS from NVIDIA, then builds DLSS for your PC: about 25 minutes, '
              + '3 GB of free memory and 3 GB of disk space while it builds, 100 MB once done. FSR4 comes with it.'
            : 'MHForever downloads HelixSR (about 280 MB) and keeps its FSR4 (40 MB). A minute or two.'}
        </span>
        {asking && (
          <>
            <span className="prose">
              {dlss
                ? 'Installing means you accept HelixSR\'s Freeware License and NVIDIA\'s DLSS SDK license:'
                : 'Installing means you accept HelixSR\'s Freeware License:'}
            </span>
            <span className="path">https://github.com/lonewolf0622/HelixSR</span>
            {dlss && <span className="path">https://github.com/NVIDIA/DLSS/blob/v310.7.0/LICENSE.txt</span>}
            {dlss && <span className="prose">The DLSS built here is for this PC only: don't share it.</span>}
          </>
        )}
      </div>
      <div className="row-actions">
        {!asking && <button className="ghost mid" onClick={() => setAsking(true)}>Install…</button>}
        {asking && (
          <>
            <button className="ghost mid" onClick={() => { setAsking(false); run(dlss ? 'dlss' : 'lite'); }}>Accept and install</button>
            <button className="ghost mid" onClick={() => setAsking(false)}>Not now</button>
          </>
        )}
      </div>
    </div>
  );
}
