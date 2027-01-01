'use strict';
const assert=require('node:assert/strict');
const fs=require('node:fs');
const vm=require('node:vm');
const {fixture}=require('./network_browser_tests.js');
const run=(f,code)=>vm.runInContext(code,f.context);
const submit={preventDefault(){}};
function warns(f) {
  let prevented=false;
  const event={preventDefault(){prevented=true;}};
  f.events.beforeunload(event);
  assert.equal(event.returnValue==='',prevented);
  return prevented;
}
async function fresh(saved=null) {
  return fixture(true,true,false,true,'',true,{scheduleSupport:true,savedMessageSchedule:saved});
}
(async()=>{
  const seed=await fixture(true,true,false,false,'',true,{scheduleSupport:true});
  seed.prepareMessage('qrss','CQ TEST');
  seed.elements['message-minute'].value='17';
  seed.elements['message-second'].value='43';
  seed.elements['message-interval'].value='20';
  seed.elements['message-form'].oninput();await seed.elements['message-form'].onsubmit(submit);
  const {start_minute,start_second,repeat_minutes,enabled}=seed.savedMessageSchedule;
  assert.deepEqual([start_minute,start_second,repeat_minutes,enabled],[17,43,20,false]);
  for(const saved of [null,seed.savedMessageSchedule,{...seed.savedMessageSchedule,enabled:true}]) {
    const f=await fresh(saved);
    assert.equal(run(f,'localAuthenticated'),false);
    assert.equal(f.elements['message-settings'].disabled,true);
    assert.equal(warns(f),false,'fresh locked readback is clean');
    await f.elements['local-login'].onsubmit(submit);
    assert.equal(warns(f),false,'login and automatic settings readback are clean');
    await f.elements.refresh.onclick();assert.equal(warns(f),false,'status refresh is clean');
    // The fixture normally fires timers immediately. Model the 800 ms debounce.
    let autosave;
    const timer=f.context.setTimeout, cancel=f.context.clearTimeout;
    f.context.setTimeout=(fn,ms)=>{
      if(ms!==800)return timer(fn,ms);
      autosave=fn;
      return fn;
    };
    f.context.clearTimeout=id=>{
      if(id===autosave)autosave=undefined;
      else cancel(id);
    };
    if(saved)assert.deepEqual(['minute','second','interval'].map(key=>Number(f.elements['message-'+key].value)),[17,43,20]);
    for(const [field,value] of Object.entries({
      text:saved?'':'E',frequency:'135510',dot:'2',mode:'fskcw',minute:'59',second:'0',interval:'30'
    })) {
      const input=f.elements['message-'+field],original=input.value;
      const edit=next=>{
        input.value=next;
        f.elements['message-form'].oninput({target:input});
        if(field==='mode')input.onchange();
      };
      edit(value);
      assert.equal(warns(f),true,'changed '+field+' warns');
      await f.elements.refresh.onclick();
      assert.equal(input.value,value,'refresh preserves '+field+' draft');
      assert.equal(warns(f),true,'refresh preserves '+field+' warning');
      edit(original);
      assert.equal(warns(f),false,'reverting '+field+' clears warning');
    }
    if(saved) {
      const minute=f.elements['message-minute'];
      minute.value='31';
      f.elements['message-form'].oninput({target:minute});
      if(saved.enabled) {
        assert.equal(autosave,undefined,'active schedule cannot be overwritten by a draft');
        assert.equal(f.elements['message-submit'].disabled,true);
        continue;
      }
      assert.equal(typeof autosave,'function');
      await autosave();
      assert.equal(f.drafts.qrss.start_minute,31);
      assert.equal(f.drafts.qrss.enabled,false);
      assert.equal(f.savedMessageSchedule.start_minute,17);
      assert.equal(warns(f),true,'autosave does not apply the edited schedule');
      f.elements['message-text'].value='NEW';f.elements['message-form'].oninput();
      f.elements['message-schedule-adopt'].onclick();assert.equal(warns(f),false,'adopting saved schedule is clean');
      assert.equal(Number(minute.value),17);
      f.elements['message-interval'].value='25';
      f.elements['message-text'].value='NEW';f.elements['message-form'].oninput();
      await f.elements['message-form'].onsubmit(submit);assert.equal(warns(f),false,'confirmed save is clean');
      assert.equal(f.savedMessageSchedule.repeat_minutes,25);
      assert.equal(f.savedMessageSchedule.enabled,false);
      f.elements['message-second'].value='52';
      f.elements['message-text'].value='LATER';f.elements['message-form'].oninput();
      f.loseScheduleSave=true;await f.elements['message-form'].onsubmit(submit);
      assert.equal(f.elements['message-second'].value,'52');
      assert.equal(warns(f),true,'unconfirmed save preserves warning');
    }
  }
  for(const edit of [
    f=>{f.form.schedules.value='240 / 0';f.elements.config.oninput();},
    f=>f.elements['consumer-network-form'].oninput(),
    f=>f.elements['consumer-station-form'].oninput(),
    f=>f.elements['engineering-station-form'].listeners.input(),
    f=>f.elements['engineering-network-form'].listeners.input(),
    f=>f.elements['hostname-input'].listeners.input(),
  ]) {
    const f=await fresh();edit(f);assert.equal(warns(f),true,'other drafts retain navigation protection: '+edit.toString());
  }
  const late=await fresh(seed.savedMessageSchedule);await late.elements['local-login'].onsubmit(submit);
  const submittedSecond=late.elements['message-second'].value;
  late.elements['message-text'].value='SUBMITTED';late.elements['message-form'].oninput();
  const previous=late.context.fetch;let finish;
  late.context.fetch=async(...args)=>{
    const response=await previous(...args);
    if(args[0].endsWith('message-schedule')&&args[1].method==='PUT') {
      const json=response.json;response.json=()=>new Promise(resolve=>{finish=async()=>resolve(await json());});
    }
    return response;
  };
  const saving=late.elements['message-form'].onsubmit(submit);await new Promise(setImmediate);
  assert.equal(typeof finish,'function');
  late.elements['message-second'].value='58';
  late.elements['message-text'].value='NEWER';late.elements['message-form'].oninput();
  await finish();await saving;assert.equal(warns(late),true,'late edits survive confirmed save');
  late.elements['message-text'].value='SUBMITTED';late.elements['message-form'].oninput();
  assert.equal(late.elements['message-second'].value,'58');
  assert.equal(warns(late),true,'a newer start second remains unsaved');
  late.elements['message-second'].value=submittedSecond;late.elements['message-form'].oninput();
  assert.equal(warns(late),false,'confirmed submitted values form the baseline');
  for(const target of ['hostname-continue','consumer-resume']) {
    const f=await fresh(seed.savedMessageSchedule);let confirmations=0;
    f.context.confirm=()=>{confirmations++;return false;};
    const handler=target==='hostname-continue'?f.elements[target].onclick:f.elements[target].listeners.click;
    let prevented=false;const event={preventDefault(){prevented=true;}};
    handler(event);assert.equal(confirmations,0,'saved text does not prompt on continuation');
    f.elements['message-text'].value='';f.elements['message-form'].oninput();handler(event);
    assert.equal(confirmations,1);assert.equal(prevented,true,'continuation preserves unsaved draft when cancelled');
  }
  const html=fs.readFileSync(__dirname+'/../src/network/web/index.html','utf8');
  assert.doesNotMatch(html,/id="(?:reload-config|settings-actions)"|class="documentation-note"/);
  assert.match(html,/data-help="WSPR dial and schedules"/,'contextual help remains');
  console.log('Unsaved-change navigation regression tests passed');
})().catch(error=>{console.error(error);process.exitCode=1;});
