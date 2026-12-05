import { cameraPositions, EditionSwitches, Segments, type EditionProps, type EditionSwitch } from './EditionOptions';

// Freedom DX's own options (launcher/native/fdx_config.hpp), written into FDXDAT/CONFIG.BIN before each start. Its
// minimap scale is not offered: the HUD size scales the whole quest HUD instead.

// The fields of view FUComplete offers, as Freedom DX's byte holds them (95 is the game's own).
const fieldsOfView = [[95, 'Default'], [111, 'Minor'], [127, 'Moderate'], [143, 'Extreme']] as const;
const dosBonuses = [[0, 'Off'], [1, 'Blue Poogie'], [2, 'Pink Poogie']] as const;
const switches: readonly EditionSwitch[] = [
  ['fdxHoldToGather', 'Hold to gather', 'Hold the gather button while crouched to keep gathering.'],
  ['fdxTrueRaw', 'True raw', 'Weapons show their true raw attack.'],
  ['fdxInstantSupply', 'Instant supply box', 'Removes the delay when taking items from the supply box.'],
  ['fdxFelyneSkills', 'Visible Felyne skills', "Shows each Felyne's skill set."],
  ['fdxDrinkBuff', 'Gathering Hall drink buff', 'Press Circle at the Gathering Hall table for a health and stamina bonus based on your Felyne chefs.'],
  ['fdxLaoEarlyKill', 'Early Lao-Shan Lung kill', 'Lao-Shan Lung can be killed before the last area.'],
  ['fdxSnsDebuff', 'Sword & Shield as in Dos', 'Sword & Shield sharpness and damage multiplier of 1.2 instead of 1.5.'],
  ['fdxOfflineTreasure', 'Offline treasure quests', 'Treasure quests can be taken alone in the offline Gathering Hall.'],
  ['fdxFileReplacer', 'File replacer', 'Loads replacement files from FDXDAT/NATIVEPSP on the memory stick.'],
];

export function FdxOptions({ s, onChange, toggle }: EditionProps) {
  const fov = fieldsOfView.some(([v]) => v === s.fdxFov) ? (s.fdxFov as number) : 95;
  return (
    <>
      <div className="srow">
        <div className="slabel"><b>Field of view</b><span>Camera field of view in quests.</span></div>
        <Segments label="Field of view" value={fov} choices={fieldsOfView} onPick={(v) => onChange({ fdxFov: v })} />
      </div>
      <div className="srow">
        <div className="slabel"><b>Starting camera height</b><span>Initial camera height in quests, from 1 (lowest) to 5 (highest). Default: 4.</span></div>
        <Segments label="Starting camera height" value={s.fdxCamera ?? 4} choices={cameraPositions} onPick={(v) => onChange({ fdxCamera: v })} />
      </div>
      <div className="srow">
        <div className="slabel"><b>Dos connection bonuses</b><span>The rewards of connecting to Monster Hunter Dos, with the Poogie outfit chosen.</span></div>
        <Segments label="Dos connection bonuses" value={s.fdxDosBonus ?? 0} choices={dosBonuses} onPick={(v) => onChange({ fdxDosBonus: v })} />
      </div>
      <EditionSwitches s={s} onChange={onChange} toggle={toggle} switches={switches} />
    </>
  );
}
