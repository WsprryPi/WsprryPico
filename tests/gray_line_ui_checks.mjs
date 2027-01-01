// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
export async function checkUnsetSettings({evaluate,section,click,idle,capture}) {
  const empty=await evaluate(`Promise.all(['gray-line','rf-calibration'].map(p=>api(p).then(r=>({saved:r.data.saved,healthy:r.data.storage_healthy}))))`);
  assert.deepEqual(empty,[{saved:null,healthy:true},{saved:null,healthy:true}],'production handlers report healthy unset settings');
  for(const id of ['solar-1-status','rf-calibration-status']) {
    const text=await evaluate(`document.getElementById('${id}').textContent`);
    assert.match(text,/No standalone station configuration is applied/);
    assert.doesNotMatch(text,/unavailable|unsupported|another Pico/);
  }
  assert.equal(await evaluate('document.getElementById("radio-result-reveal").hidden'),true);
  assert.equal(await evaluate('document.querySelector("#gray-line-controls fieldset").disabled'),true);
  assert.equal(await evaluate('document.getElementById("rf-manual-ppm").disabled'),true);
  await evaluate(`globalThis.emptyApi=api;globalThis.emptyWrites=[];api=async(...args)=>{if(args[1]&&args[1]!=='GET')emptyWrites.push(args[0]);return emptyApi(...args)};`);
  for(const id of ['solar-1-save','rf-calibration-save']) {
    assert.equal(await evaluate(`document.getElementById('${id}').disabled`),true);
    await click(id);await idle();
  }
  assert.deepEqual(await evaluate('emptyWrites'),[],'unset settings never enable a mutation');
  await section('advanced-scheduling');await capture('gray-line-unset');
  await section('time-calibration');await capture('time-calibration');
  await evaluate('api=emptyApi');
}

export async function checkUnsetGrayDraft({evaluate,section,idle}) {
  await section('advanced-scheduling');await idle();
  await evaluate(`globalThis.grayDraftApi=api;const field=document.querySelector('[data-solar="morningUpper"]');field.value='7';field.dispatchEvent(new Event('input',{bubbles:true}));
    api=async(...args)=>{const r=await grayDraftApi(...args);return args[0]==='solar'&&(!args[1]||args[1]==='GET')?{...r,data:{...r.data,applied:null}}:r};`);
  await evaluate('grayLineEditor.load()');
  assert.equal(await evaluate(`document.querySelector('[data-solar="morningUpper"]').value`),'7');
  assert.match(await evaluate('document.getElementById("solar-1-status").textContent'),/entries are preserved/);
  assert.equal(await evaluate('document.getElementById("solar-1-save").disabled'),true);
  await evaluate('api=grayDraftApi');await evaluate('grayLineEditor.load()');
  assert.equal(await evaluate(`document.querySelector('[data-solar="morningUpper"]').value`),'7');
  assert.equal(await evaluate('document.getElementById("solar-1-adopt").disabled'),false);
  await evaluate('document.getElementById("solar-1-discard").click()');
}

export async function checkGrayLine({evaluate,section,idle,capture}) {
  await section('advanced-scheduling');
  await evaluate('grayLineEditor.read()');await idle();
  assert.equal(await evaluate("document.querySelectorAll('[data-solar=basic]').length"),1);
  await evaluate("document.querySelector('#gray-line-controls [data-edit-basic]').click()");
  await idle();
  assert.equal(await evaluate("document.querySelector('#basic-wspr [data-solar=basic]').getClientRects().length>0"),true);
  assert.equal(await evaluate(`document.querySelector('#wspr-editor input, #wspr-editor textarea, #wspr-editor select')===document.querySelector('[data-solar=basic]')`),true);
  assert.equal(await evaluate(`(()=>{const basic=document.querySelector('[data-solar=basic]'),help=basic.closest('label').nextElementSibling;
    return help.getClientRects().length>0 && basic.getAttribute('aria-describedby').split(' ').includes(help.id) && help.querySelector('code').textContent==='20m 20m 0';})()`),true,'Basic example is visible and accessible beside the input');
  await section('advanced-scheduling');
  const query=`document.querySelector('#gray-line-controls [data-solar="morning"]')`;
  const read=()=>evaluate("api('solar').then(r=>r.data)");
  async function waitStatus(needle) {
    for(let n=0;n<100;n++){
      const text=await evaluate('document.getElementById("solar-1-status").textContent');
      if(needle.test(text)){await idle();return;}
      await new Promise(resolve=>setTimeout(resolve,100));
    }
    assert.fail(await evaluate('document.getElementById("solar-1-status").textContent'));
  }
  const change=async (key,value)=>evaluate(`(()=>{const e=document.querySelector('[data-solar="${key}"]');e[e.type==='checkbox'?'checked':'value']=${JSON.stringify(value)};e.dispatchEvent(new Event('input',{bubbles:true}));})()`);
  assert.equal(await evaluate(`${query}.matches(':disabled')`),false);
  const original=await read();
  assert.equal(original.applied.windows.morning.lower_mdeg,-6000);
  await change('basic','20m 20m 0');
  await waitStatus(/Draft saved/);
  assert.equal((await read()).draft.lists.basic,'20m 20m 0');
  const list='20m, 0 14.0956MHz';
  await change('basic',list);
  await waitStatus(/Draft saved/);
  const basicDraft=await read();
  assert.deepEqual(basicDraft.applied,original.applied);
  assert.equal(basicDraft.draft.lists.basic,list);
  assert.equal(await evaluate("document.querySelector('#basic-wspr button:last-of-type').disabled"),false);
  await change('morning',true);
  await waitStatus(/Draft saved/);
  const staged=await read();
  assert.deepEqual(staged.applied,original.applied);
  assert.equal(staged.draft.windows.morning.enabled,true);
  await evaluate("document.querySelector('#basic-wspr button:last-of-type').click()");await waitStatus(/Applied for future/);
  const applied=await read();assert.deepEqual(applied.applied,staged.draft);assert.equal(applied.draft,null);
  await change('morningList','1234567');await waitStatus(/reconcile/);
  assert.equal(await evaluate(`document.querySelector('[data-solar="morningList"]').value`),'1234567');
  assert.deepEqual((await read()).applied,applied.applied);
  await evaluate('grayLineEditor.read()');
  await evaluate('document.getElementById("solar-1-discard").click()');
  await change('morningLower','6');
  assert.equal(await evaluate('document.getElementById("solar-1-save").disabled'),true);
  await waitStatus(/lower angle/);
  await capture('gray-line-validation');
  await evaluate('document.getElementById("solar-1-discard").click()');
  await change('morning',false);await waitStatus(/Draft saved/);
  await evaluate("document.getElementById('solar-1-save').click()");await waitStatus(/Applied for future/);
  assert.equal((await read()).applied.windows.morning.enabled,false);
  await capture('gray-line');
}
