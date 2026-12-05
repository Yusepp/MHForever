import { cameraPositions, EditionSwitches, Segments, type EditionProps, type EditionSwitch } from './EditionOptions';

// FUComplete's own options (launcher/native/fuc_config.hpp), written into its CONFIG.BIN before each start. Its true raw
// display is the "Show true weapon values" switch of the Game section, and its minimap size is not offered: the HUD size
// scales the whole quest HUD instead.

const saveRegions = [['ULJM05500', 'JP'], ['ULUS10391', 'NA'], ['ULES01213', 'EU']] as const;
const saveRegionNames: Record<string, string> = { ULJM05500: 'Japanese (Portable 2nd G)', ULUS10391: 'North American', ULES01213: 'European' };
const fieldsOfView = [['default', 'Default'], ['minor', 'Minor'], ['moderate', 'Moderate'], ['extreme', 'Extreme']] as const;
const switches: readonly EditionSwitch[] = [
  ['fucDosAudio', 'Dos battle themes', 'Replaces the Jungle, Desert, Swamp, Snowy Mountain, Volcano and Tower battle themes with those from Monster Hunter Dos.'],
  ['fucHornTweak', 'Hunting horn tweak', 'Notes clear only when the weapon is sheathed; side swings deal more damage and the hilt jab cuts.'],
  ['fucLaoEarlyKill', 'Early Lao-Shan Lung kill', 'Lao-Shan Lung, Ash Lao-Shan Lung and Shen Gaoren can be killed before area 5. Online, a player with the patch must enter the area first.'],
  ['fucFullChest', 'Guildhall full chest', 'Equipment can be changed at the Guildhall item chest. Offline only.'],
  ['fucDrinkBuff', 'Guildhall drink buff', 'Press Circle at the Guildhall table for a health and stamina bonus based on your Felyne chefs.'],
];

export function FucOptions({ s, onChange, toggle }: EditionProps) {
  const region = s.fucSaveRegion ?? 'ULUS10391';
  return (
    <>
      <div className="srow">
        <div className="slabel"><b>Saves</b><span>{`FUComplete uses ${saveRegionNames[region] ?? region} saves.`}</span></div>
        <Segments label="FUComplete saves" value={region} choices={saveRegions} onPick={(v) => onChange({ fucSaveRegion: v })} />
      </div>
      <div className="srow">
        <div className="slabel"><b>Field of view</b><span>Camera field of view in quests.</span></div>
        <Segments label="Field of view" value={s.fucFov ?? 'default'} choices={fieldsOfView} onPick={(v) => onChange({ fucFov: v })} />
      </div>
      <div className="srow">
        <div className="slabel"><b>Starting camera height</b><span>Initial camera height in quests, from 1 (lowest) to 5 (highest). Default: 4.</span></div>
        <Segments label="Starting camera height" value={s.fucCamera ?? 4} choices={cameraPositions} onPick={(v) => onChange({ fucCamera: v })} />
      </div>
      <EditionSwitches s={s} onChange={onChange} toggle={toggle} switches={switches} />
    </>
  );
}
