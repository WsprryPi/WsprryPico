// Native shipped editor, real HTTP/crypto/journals; synthetic board only.
import assert from 'node:assert/strict';
export async function checkSi5351({evaluate,section,click,idle,capture}) {
  await section('radio-pins'); await idle();
  await evaluate(`globalThis.siOriginalPins=structuredClone(currentConfig.pins);globalThis.siWrites=[];globalThis.siApi=api;api=async(...a)=>{if(a[1] && a[1]!=='GET')siWrites.push(structuredClone(a));return siApi(...a)};
    document.getElementById('config').elements.rf_engine.value='i2c';document.getElementById('config').elements.rf_engine.dispatchEvent(new Event('change',{bubbles:true}));`);
  assert.equal(await evaluate(`document.getElementById('si5351-settings').hidden`),false);
  assert.equal(await evaluate(`document.getElementById('si5351-settings').nextElementSibling.id`),'gps-setup','I2C setup precedes GPS');
  assert.equal(await evaluate(`document.querySelector('[name="rf_engine"] option[value="i2c"]').textContent`),'Si5351');
  const guidance = await evaluate(`Array.from(document.querySelectorAll('#si5351-settings p:not([data-si-status])'), p => p.textContent)`);
  assert.equal(guidance.length,2,'compact setup shows the supported references and tested example');
  assert.match(guidance[0],/25 or 27 MHz external clock into XA or a passive crystal across XA\/XB/);
  assert.match(guidance[1],/Tested example: QRP Labs Rev\. 6 with a 25 MHz TCXO into XA/);

  assert.equal(await evaluate(`document.getElementById('gpio-drive-form').hidden && document.getElementById('rf-calibration-form').hidden`),true);
  assert.equal(await evaluate('siWrites.length'),0);
  for(const [id,title,selector] of [
    ['rf-output','RF Output','[name=rf_engine]'],['i2c-setup','I2C Setup','[data-si=pair]'],
    ['si5351-setup','Si5351 Setup','[data-si=reference_hz]'],['gps-setup','GPS Setup','[data-gps=enabled]']
  ]) {
    assert.deepEqual(await evaluate(`(()=>{const rollup=document.getElementById('${id}'),summary=rollup.querySelector(':scope > summary'),field=rollup.querySelector('${selector}');
      rollup.open=false;
      const closed=!field.checkVisibility() && summary.checkVisibility();
      summary.click();
      return [summary.textContent,closed,field.checkVisibility()];})()`),[title,true,true],id);
  }
  await evaluate(`document.getElementById('i2c-setup').open=false`);
  await click('save-pins'); await idle();
  assert.equal(await evaluate('siWrites.length'),0,'incomplete draft refuses before mutation');
  assert.equal(await evaluate('document.activeElement.dataset.si'),'pair');
  await evaluate(`globalThis.siSet=(name,value)=>{const e=document.querySelector('[data-si="'+name+'"]');e.value=value;e.dispatchEvent(new Event('change',{bubbles:true}))};
    siSet('pair','1');siSet('reference_hz','25000000');siSet('reference_source','crystal');siSet('crystal_load_pf','8');siSet('transmit_output','0');
    siSet('reference_source','external_xa');siSet('loopback_output','2');siSet('loopback_input_gp','7');`);
  assert.equal(await evaluate(`document.querySelector('[data-si="crystal_load_pf"]').disabled`),true);
  assert.equal(await evaluate(`si5351Editor.read().settings.crystal_load_pf`),null);
  assert.equal(await evaluate(`document.querySelectorAll('#si5351-settings [data-si^="rf_gate_"]').length`),0);
  await evaluate(`siSet('reference_use','trusted_local')`);
  assert.equal(await evaluate('si5351Editor.read().settings.trusted_uncertainty_ppb'),500);
  assert.deepEqual(await evaluate(`(()=>{
    const editor=WsprrySi5351.create(document.createElement('div'),{compact:true});
    const {settings,pair}=si5351Editor.read();
    editor.show(true);
    editor.load({...settings,trusted_uncertainty_ppb:125,rf_gate_gp:0,rf_gate_active_high:false},pair);
    const saved=editor.read().settings,allocated=editor.pinAssignments().rf_gate_gp;
    editor.load(settings,pair);
    return [saved.trusted_uncertainty_ppb,saved.rf_gate_gp,saved.rf_gate_active_high,allocated,editor.pinAssignments().rf_gate_gp];
  })()`),[125,0,false,0,null],'saved uncertainty and engineering gate wiring survive readback without leaking between loads');
  await evaluate(`siSet('trusted_uncertainty_ppb','100');siSet('loopback_output','')`);
  assert.deepEqual(await evaluate(`(()=>{const s=si5351Editor.read().settings;return [s.loopback_output,s.loopback_input_gp,s.reference_use,s.trusted_uncertainty_ppb]})()`),[null,null,'measurement_only',null]);
  await evaluate(`siSet('transmit_output','1');siSet('loopback_output','0')`);
  assert.equal(await evaluate('si5351Editor.read().settings.loopback_output'),0);
  await evaluate(`siSet('transmit_output','0');siSet('loopback_output','2')`);
  assert.deepEqual(await evaluate(`Array.from(document.querySelector('[data-si="drive_ma"]').options,o=>[o.value,o.textContent])`),[['2','2 mA'],['4','4 mA'],['6','6 mA'],['8','8 mA']]);
  const originalDrive=await evaluate('si5351Editor.read().settings.drive_ma');
  for(const ma of [2,4,6,8]) {
    await evaluate(`siSet('drive_ma','${ma}')`);
    assert.equal(await evaluate('si5351Editor.read().settings.drive_ma'),ma);
  }
  await evaluate(`siSet('drive_ma','${originalDrive}')`);
  assert.equal(await evaluate('siWrites.length'),0,'draft changes have no writes');
  await capture('si5351-settings');
  await capture('si5351-details');
  await click('save-pins'); await idle();
  assert.equal(await evaluate('siWrites.length'),1);
  assert.equal(await evaluate('siWrites[0][0]'),'config/update');
  assert.deepEqual(await evaluate('Object.keys(siWrites[0][2].config).sort()'),['pins','si5351']);
  assert.equal(await evaluate('currentConfig.pins.engine'),'i2c');
  assert.equal(await evaluate('currentConfig.si5351.loopback_output'),2);
  assert.equal(await evaluate('currentConfig.si5351.loopback_input_gp'),7);
  assert.match(await evaluate('document.getElementById("pins-status").textContent'),/saved/i);
  await evaluate(`document.getElementById('config').elements.rf_engine.value='direct';document.getElementById('config').elements.rf_engine.dispatchEvent(new Event('change',{bubbles:true}))`);
  assert.equal(await evaluate('Number(document.getElementById("config").elements.rf_gp.value)'),await evaluate('siOriginalPins.rf_gp'),'direct GPIO draft retained');
  await click('save-pins');await idle();
  assert.equal(await evaluate('currentConfig.pins.engine'),'direct');
  assert.equal(await evaluate('currentConfig.si5351.loopback_output'),2,'inactive settings retained');
  assert.equal(await evaluate('document.getElementById("si5351-settings").hidden'),true);
  await evaluate('api=siApi');
  await section('wspr-editor');await idle();
  await click('standalone-frequency');
  await evaluate(`document.getElementById('standalone-frequency').focus();document.execCommand('selectAll');document.execCommand('insertText',false,'144489000')`);
  assert.equal(await evaluate(`document.getElementById('standalone-frequency').value`),'144489000','native dial input retains all nine 2 m digits');
  await click('standalone-frequency-discard');await idle();
}
