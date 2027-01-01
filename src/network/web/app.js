'use strict';
// Pure ownership calculation used by the settings selects and offline checks.
function pinOwners(plan, except, si5351 = {}) {
  const owners = new Map();
  const claim = (gp, role) => { if (gp !== null && gp !== undefined && role !== except) owners.set(gp, role); };
  claim(plan.rf_gp, 'RF output'); claim(plan.button_gp, 'Switch');
  if(plan.engine==='i2c') {
    const pair=[[0,1],[4,5],[8,9],[12,13],[16,17],[20,21],[2,3],[6,7],[10,11],[14,15],[18,19],[26,27]][plan.i2c_pair];
    if(pair) {claim(pair[0],'I²C SDA');claim(pair[1],'I²C SCL');}
    claim(si5351.loopback_input_gp,'Loopback'); claim(si5351.rf_gate_gp,'RF gate');
  }
  claim(plan.amplifier_gp, 'Amplifier');
  (plan.lpf_gps || []).forEach((gp,i) => claim(gp, 'LPF ' + (i+1)));
  if (plan.indicator === 'external') claim(plan.indicator_gp, 'Indicator');
  return owners;
}
if (typeof module !== 'undefined') module.exports = {pinOwners};

const $ = id => document.getElementById(id);
const pageIdentity = WsprryPicoPresentation.create(document);
const canonicalHostname = WsprryPicoPresentation.canonicalHostname;
const passwordFields = ['local-password','config-password','consumer-password','retirement-password','pico-new-password','pico-confirm-password'];
function setPasswordVisible(id, visible) {
  const input = $(id), toggle = $(id + '-toggle');
  const blocked = input.readOnly || input.disabled || input.matches?.(':disabled');
  visible = Boolean(visible && !blocked);
  // Keep the same input node and its selection; only presentation changes.
  const type = visible ? 'text' : 'password';
  if (input.type !== type) {
    const start = input.selectionStart, end = input.selectionEnd, direction = input.selectionDirection;
    input.type = type;
    if (start !== null && start !== undefined) input.setSelectionRange(start,end,direction);
  }
  const name = id === 'local-password' ? $('local-password-label').textContent.replace(/^[A-Z]/,c => c.toLowerCase()) : id === 'retirement-password' ? 'Pico password' : id === 'pico-new-password' ? 'new Pico password' : id === 'pico-confirm-password' ? 'password confirmation' : 'Wi-Fi password';
  const label = (visible ? 'Hide ' : 'Show ') + name;
  toggle.setAttribute('aria-label',label);
  toggle.setAttribute('aria-pressed',String(visible));
  toggle.title = label;
  toggle.disabled = Boolean(blocked);
  $(id + '-slash').toggleAttribute('hidden',!visible);
}
function clearPassword(id) {
  $(id).value = '';
  setPasswordVisible(id,false);
}
function clearPasswords() { for (const id of passwordFields) clearPassword(id); }
for (const id of passwordFields) {
  $(id + '-toggle').onclick = () => setPasswordVisible(id,$(id).type === 'password');
  setPasswordVisible(id,false);
}
for (const [form,id] of [['local-login','local-password'],['config','config-password'],['consumer-network-form','consumer-password']])
  $(form).onreset = () => setPasswordVisible(id,false);

const requestId = () => typeof crypto.randomUUID === 'function' ? crypto.randomUUID().replaceAll('-','') :
  [...crypto.getRandomValues(new Uint8Array(16))].map(b => b.toString(16).padStart(2,'0')).join('');
const radio = globalThis.WsprryPicoConsumerRadio?.createClient();
let session = requestId();
let capabilitiesBoot = null, pinChoices = null, filterSaved = null;
let revision = '', currentConfig = null, snapshot = null, capabilities = null, busy = false, online = false, dirty = false, observedAt = '';
let nativeStopUnknown = false, disablePending = false;
const si5351Editor = $('si5351-settings') ? WsprrySi5351.create($('si5351-settings'), {
  compact:true,
  changed:()=>{dirty=true;showDraftComparison();lockPins();}
}) : null;
const gpsEditor = $('gps-settings') ? WsprryGps.create($('gps-settings'), {
  compact:true,scheduleContainer:$('automatic-beacon-controls'),
  changed:()=>{dirty=true;showDraftComparison();lockPins();}
}) : null;
function syncRfEngine() {
  const field=$('config').elements.rf_engine;
  const supported=Boolean(si5351Editor) && WsprryControl.supported('si5351',capabilities?.si5351);
  if(field) field.querySelector('[value="i2c"]').disabled=!supported;
  const selected=field?.value==='i2c';
  si5351Editor?.show(selected);
  if($('direct-rf-pin')) $('direct-rf-pin').hidden=selected;
  for(const id of ['gpio-drive-form','rf-calibration-form']) if($(id)) $(id).hidden=selected;
  if($('config').elements.rf_gp) $('config').elements.rf_gp.disabled=selected;
}
const submissions = WsprrySubmission.create(document, {
  refuse: text => notice(text,true),
  controls: () => {
    const choices = [];
    if (accessLoginPending) choices.push({id:'cancel',label:'Cancel login',run:closeAccess});
    if (controlsUnlocked() && (radio || localIdentity)) choices.push({id:'lock',label:'Lock controls',run:lockAccess});
    return choices;
  }
});
// A foreground intent owns presentation immediately while an earlier polling
// exchange drains. Background reads never disable explicit operator controls.
const uiBusy = () => submissions.pending ? !submissions.token.background : busy;
let observedClockMs = 0;
let udpEditor = null;
let loggingSnapshot = null, loggingRevision = '', loggingBusy = false, loggingEpoch = 0, loggingEdited = false;
let loadingSettings = false, settingsLoadedBoot = null;
let observationEpoch = 0, operationsSnapshot = null, operationsTarget = null, consoleObservedMs = 0, privateStatusVisible = false;
const consolePut = (id,text) => { const e=$(id); if(e && e.textContent!==text) e.textContent=text; };
function consoleState(state,explanation,problem = '') {
  if ($('console-state')) $('console-state').hidden = /^(?:Transmitter |Job )?empty$/i.test(state);
  consolePut('console-announcement',state+'. '+(problem || explanation));
  consolePut('console-state',state);
  // Routine state explanations stay out of the panel; recovery guidance remains visible.
  const warning=Boolean(problem) || /recovery required|pause awaiting save|reset required|status unavailable|reset unconfirmed/i.test(state);
  consolePut('console-warning',warning?(problem || explanation):'');
  $('console-warning').hidden=!warning;
}
function clearConsole(reason = 'Read a fresh observation before using controls.') {
  operationsSnapshot=null; consoleObservedMs=0;
  if ($('signal-required')) $('signal-required').hidden=true;
  consoleState(reconnectRunning ? 'Reset unconfirmed · reconnecting' : restartSent ? 'Reset unconfirmed' : 'Status unavailable',reason);
  for(const id of ['state','output','clock','owner','network']) consolePut(id,'Unknown');
  consolePut('job-progress','Progress unavailable · status unknown');
  consolePut('discovery-help','');
  for(const field of ['mode','frequency','message','progress','correction']) consolePut('console-'+field,'Unavailable');
  consolePut('console-progress','Unknown');
  consolePut('console-frequency-label','Frequency');
  consolePut('console-next',''); $('console-next-item').hidden=true;
  consolePut('console-actions','');
}
function clearPrivateStatus() {
  privateStatusVisible=false; settingsLoadedBoot=null;
  gpsEditor?.observation(null);
  clearConsole('Signed out. Read-only transmitter status remains available.');
  for(const id of ['job-result','message-result','job-progress','standalone-status','recovery','saved-active-status','saved-readback','hostname-status','pico-password-status','progress-settings-status','progress-station-status','progress-engineering-station-status','progress-engineering-network-status','message-schedule-status']) consolePut(id,'');
  if($('saved-readback-details')) $('saved-readback-details').hidden=true;
  hostnameState=null; picoPasswordState=null; messageScheduleReadback=null; appliedMessage=null;
  timingEditor?.invalidate(); filterEditor?.invalidate(); filterSaved=null; calibrationEditor?.invalidate(); ntpTimeoutEditor?.invalidate(); grayLineEditor?.invalidate(); driveEditor?.invalidate(); frequencyEditor?.invalidate();
  for(const id of ['rf-calibration-status','ntp-timeout-status','gpio-drive-status','gpio-drive-draft-status','standalone-frequency-status']) consolePut(id,'Controls locked. Read this setting again after unlocking; your entry is preserved.');
  $('draft-comparison').replaceChildren();
  requireReadback(Boolean(saveAttempt));
}
function renderConsole() {
  if (!operationsSnapshot) return;
  privateStatusVisible=true;
  if ($('signal-required')) $('signal-required').hidden=!(
    operationsSnapshot.standalone.storage_healthy && operationsSnapshot.standalone.schedules.length===0 &&
    operationsSnapshot.message_schedule.state==='not_configured');
  const view=WsprryOperations.model(operationsSnapshot,capabilities,session);
  consoleState(nativeStopUnknown ? 'Native stop unconfirmed' : view.state,nativeStopUnknown ? 'Read stop status to confirm output and ownership. Your settings drafts are preserved.' : view.explanation,nativeStopUnknown ? 'Read stop status to confirm output and ownership. Your settings drafts are preserved.' : view.warning);
  if($('console-state')) $('console-state').hidden=operationsSnapshot.job.state==='empty' && !view.warning && !nativeStopUnknown && view.state!=='Recovery required';
  for(const field of ['mode','frequency','message','progress','next','correction','actions']) consolePut('console-'+field,view[field]);
  consolePut('console-frequency-label',view.frequencyLabel);
  $('console-next-item').hidden=!view.next;
}
function consoleTick() {
  if(consoleObservedMs && Date.now()-consoleObservedMs>15000) {
    ++observationEpoch; snapshot=null; markTitleStale(); clearConsole('The observation is over 15 seconds old. RF output and current job state are unknown.'); controls(false);
  }
}

function utcNowMs() {
  const value = snapshot?.standalone?.utc_now_ns;
  if (observedClockMs && ['synchronized','holdover'].includes(snapshot?.standalone?.clock_state) && typeof value === 'string' && /^\d+$/.test(value))
    return Number(BigInt(value)/1000000n) + Math.max(0,Date.now()-observedClockMs);
  return Date.now();
}
function utcFieldMs(input) {
  return globalThis.WsprryUtcDateTime ? WsprryUtcDateTime.parse(input.value)?.ms ?? NaN : Date.parse(input.value.replace(' ','T')+'Z');
}
const utcEditors = globalThis.WsprryUtcDateTime ? ['schedule-expiry']
  .map(id=>$(id)).filter(input=>input?.closest?.('[data-utc-picker]'))
  .map(input=>WsprryUtcDateTime.create(input,utcNowMs)) : [];
let picoPasswordState = null, frequencyRefreshing = false, activeEditor=null;
function radioSettingsError(error, editor = activeEditor) {
  // Automatic time/calibration reads report errors beside their controls.
  // They are not save results; explicit editor actions retain recovery below.
  if (loadingSettings && ['timeout','calibration','gray-line'].includes(editor)) return;
  const [section,label] = editor==='gray-line' ? ['advanced-scheduling','Solar Scheduling'] : ['timeout','calibration'].includes(editor) ? ['time-calibration','Time and calibration'] :
    editor==='drive' ? ['radio-pins','Radio pins'] : ['radio-settings','WSPR Configuration'];
  notice(error.message+' Open '+label+' to read the result before another save. Your entry is preserved.',true);
  $('radio-result-reveal').href='/station#'+section;
  $('radio-result-reveal').textContent='Review '+label+' result';
  $('radio-result-reveal').hidden=false;
}
const supportsAmplifier = () => globalThis.WsprryAmplifier?.supported(capabilities?.amplifier_enable) === true;
let localIdentity = null, localAuthenticated = false;
let publicStatusEpoch = 0;
let accessEpoch=0, accessLoginPending=false, accessClosing=false, accessDiscovered=false, localLocked=false;
let accessInterrupted=false;
let accessWasAuthenticated=false, accessCarrier=radio ? 'consumer' : 'unknown';
if(radio) radio.requestAllowed=()=>!accessClosing;
function renderAccess() {
  const certificate=accessCarrier==='certificate' && accessDiscovered;
  const authenticated=!accessClosing && !accessLoginPending && (radio ? localAuthenticated && radio.authenticated : localIdentity ? localAuthenticated && !localLocked : certificate && online);
  if(accessWasAuthenticated && !authenticated) clearPasswords();
  accessWasAuthenticated=authenticated;
  globalThis.WsprryDeviceReset?.access(authenticated);
  const label=certificate ? 'Certificate access information' : authenticated ? 'Lock controls' : 'Unlock controls';
  $('access-toggle').setAttribute('aria-label',label);
  $('access-toggle').title=label;
  $('access-toggle').setAttribute('data-access',certificate ? 'certificate' : authenticated ? 'unlocked' : 'locked');
  $('access-toggle').disabled=accessClosing || ['unknown','unavailable'].includes(accessCarrier);
  $('access-shackle').setAttribute('d',authenticated ? 'M7 10V7a5 5 0 0 1 9-3' : 'M7 10V7a5 5 0 0 1 10 0v3');
  $('access-state').textContent=accessClosing ? 'Locking this browser · waiting for the current request to finish.' :
    accessLoginPending ? 'Checking this login…' : accessCarrier==='unavailable' ? 'Control access unavailable. Refresh or reload to identify this connection.' : certificate ? 'Client certificate access · managed by your browser.' :
    authenticated ? 'Controls unlocked in this browser.' : 'Controls locked.';
  $('login-submit').disabled=uiBusy() || accessLoginPending || accessClosing;
}
function closeAccess(returnFocus = true) {
  if(accessLoginPending) ++accessEpoch;
  clearPassword('local-password'); clearPassword('retirement-password');
  if($('local-access').open) $('local-access').close();
  submissions.focus(returnFocus === false ? null : $('access-toggle'));
  renderAccess();
}
function openAccess() {
  if(accessClosing) return;
  if(!radio && !localIdentity) {
    $('local-heading').textContent='Certificate access';
    $('local-description').textContent='This engineering connection uses the client certificate selected by your browser. A page button cannot revoke it. Close this browser context or change its certificate selection to end certificate access.';
    $('local-login').hidden=true; $('login-recovery').hidden=true;
  }
  if(typeof $('local-access').showModal!=='function') {
    notice('This browser cannot open the access dialog. Use a current browser with modal dialog support.',true); return;
  }
  if(!$('local-access').open) $('local-access').showModal();
  (radio || localIdentity ? $('local-password') : $('access-close')).focus();
}
$('access-close').onclick=closeAccess;
$('local-access').addEventListener('keydown',event=>{
  if(event.key!=='Tab') return;
  const targets=[...$('local-access').querySelectorAll('button,input,select,textarea,a[href],summary,[tabindex]')]
    .filter(node=>{
      if(node.tabIndex<0 || node.disabled || node.matches(':disabled') || !node.getClientRects().length) return false;
      // Closed native details may retain layout boxes in Chromium. Their bodies
      // are not focusable even when getClientRects() is nonempty.
      for(let parent=node.parentElement;parent && parent!==$('local-access');parent=parent.parentElement)
        if(parent.tagName==='DETAILS' && !parent.open && node!==parent.querySelector('summary')) return false;
      return true;
    });
  const first=targets[0],last=targets.at(-1),active=document.activeElement;
  if(!first) {event.preventDefault();return;}
  if(event.shiftKey && (active===first || !targets.includes(active))) {event.preventDefault();last.focus();}
  else if(!event.shiftKey && (active===last || !targets.includes(active))) {event.preventDefault();first.focus();}
});
$('local-access').addEventListener('cancel',event=>{event.preventDefault();closeAccess();});
// Backdrop clicks deliberately do not dismiss a password/recovery operation.
$('local-access').addEventListener('close',()=>{
  clearPassword('local-password'); clearPassword('retirement-password');
});
$('access-toggle').onclick=()=>{
  if(accessWasAuthenticated && (radio || localIdentity)) return lockAccess();
  openAccess();
};
function beginLocalLock() {
  ++accessEpoch; ++observationEpoch; ++publicStatusEpoch;
  localAuthenticated=false; localLocked=true;
  cancelReconnect(); markTitleStale(); clearPasswords(); clearPrivateStatus();
  snapshot=null; requireReadback(Boolean(saveAttempt)); controls(false);
}
async function finishLock() {
  if(!accessClosing || busy) return;
  await submissions.run(async () => {
    busy=true; renderAccess();
    let confirmed=false;
    try {
      if(radio) await radio.logout();
      else await local('logout','POST',{});
      confirmed=true;
    } catch(error) {
      notice('Controls locked in this browser. Remote logout is unconfirmed; an occupied login may remain until expiry or explicit retirement. No job or save was repeated.',true);
    } finally {
      radio?.clear(); localAuthenticated=false; accessClosing=false; busy=false;
      $('local-login').hidden=false; $('local-logout').hidden=true;
      $('local-status').textContent=confirmed ? 'This browser is signed out. Accepted jobs and saved settings remain.' : 'Locally locked; remote logout unconfirmed.';
      if(confirmed) notice('This browser is signed out. Logout does not stop accepted jobs or schedules.'+(accessInterrupted ? ' An earlier request may already have been accepted. Read its result before repeating it.' : ''),accessInterrupted);
      controls(false);
    }
  },{message:'Locking this browser.'});
  controls(false);
  if(radio) await action(refreshPublicStatus,{background:true});
}
async function lockAccess() {
  if(accessClosing || !radio && !localIdentity) return;
  submissions.describe('Locking this browser. Waiting for the current bounded request; an accepted save or job remains.');
  accessInterrupted=busy; accessClosing=true; beginLocalLock();
  await finishLock();
}
async function refreshPublicStatus() {
  if (radio && !radio.authenticated) await refresh(!settingsLoadedBoot,true);
}
let messageScheduleReadback=null, messageScheduleUncertain=false, appliedMessage=null;
function editorMode() {
  return $('signal-editor').value==='cw' ? $('message-mode').value : 'wspr';
}
if ($('signal-select')) $('signal-select').onclick=()=>{
  const observed=messageScheduleReadback, mode=editorMode();
  if (!observed || $('signal-select').disabled) return;
  const stop=observed.data.selection.enabled;
  if (stop && !confirm('Stop transmission immediately and select saved '+mode.toUpperCase()+' settings? Transmission will stay disabled.')) return;
  return action(async()=>{
    if (observed!==messageScheduleReadback || nativeStopUnknown || messageScheduleUncertain || mode!==editorMode())
      throw Error('Selection cancelled. Review the current Signal settings and try again.');
    clearTimeout(cwDraftTimer);
    try {
      const body={schema:'message-schedule',target:observed.data.target,select:{mode,stop}};
      const reply=checkedMessageSchedule(await api('message-schedule','PUT',body,observed.revision));
      if (reply.data.selection.mode!==mode || reply.data.selection.enabled) throw Error('Profile selection unconfirmed.');
      messageScheduleReadback=reply;
      describeMessageSchedule();
      await refresh();
    } catch(error) {
      messageScheduleUncertain=true;
      if (stop) nativeStopUnknown=true;
      throw error;
    }
  });
};
if ($('signal-editor')) $('signal-editor').onchange=()=>{
  messageSchedulingControls();
  const cw=$('signal-editor').value==='cw';
  $('wspr-editor').hidden=cw;
  $('message-section').open=cw;
  if (cw) $('message-section').scrollIntoView({block:'start'});
};
let engineeringStationDirty = false, engineeringNetworkDirty = false;
let writeState = 'readback', savedReadback = null, saveAttempt = null, retirementDiscovery = null;
let settingsRecoveryNeeded = false, settingsReviewRequested = false;

if ($('standalone-frequency-form')) $('standalone-frequency-form').onsubmit = event => event.preventDefault();
const frequencyEditor = globalThis.WsprryStandaloneFrequency && $('standalone-frequency') ? WsprryStandaloneFrequency.create({
  ranges:()=>capabilities?.execution?.frequency_ranges,
  input:$('standalone-frequency'),read:$('standalone-frequency-read'),save:$('standalone-frequency-save'),discard:$('standalone-frequency-discard'),adopt:$('standalone-frequency-adopt'),status:$('standalone-frequency-status'),
  run:frequencyAction,
  context:()=>({device_id:localIdentity?.device_id,boot_id:snapshot?.job.boot_id}),
  hasProgress:()=>supportsProgress(),
  stationActions:draft=>draft ? `Choose ${$(radio ? 'apply-station-progress' : 'apply-engineering-station-progress').textContent}.` : `Complete the station fields in WSPR Configuration, choose ${$(radio ? 'save-station-progress' : 'save-engineering-station-progress').textContent}, then ${$(radio ? 'apply-station-progress' : 'apply-engineering-station-progress').textContent}.`,
  exchange:async (method,body,match,resource = 'standalone-frequency')=>{if (!WsprryStandaloneFrequency.supported(capabilities?.standalone_frequency)) throw new Error('Standalone frequency configuration is unsupported.'); return api(resource,method,body,match,30000,true);},
  onError:error=>radioSettingsError(error,'frequency'),
  afterSave:async result=>{
    if(await reconcileConfirmedSettings(result,result.data.target,'Frequency saved. Schedule settings are ready to edit; saving a frequency does not enable schedules.'))
      await grayLineEditor?.read();
  }
}) : null;
if ($('rf-calibration-form')) $('rf-calibration-form').onsubmit = event => event.preventDefault();
if ($('ntp-timeout-form')) $('ntp-timeout-form').onsubmit = event => event.preventDefault();
const grayLineEditor = globalThis.WsprryGrayLine?.mount($('gray-line-controls'), {
  basicHost:$('basic-wspr'),
  showBasic:()=>{
    $('signal-editor').value='wspr';
    $('signal-editor').onchange();
    $('wspr-editor').closest('details').open=true;
  },
  exchange: (method,body,match)=>api('solar',method,body,match),
  expectedTarget:()=>({device_id:localIdentity?.device_id || operationsTarget?.device_id || hostnameState?.target.device_id,boot_id:snapshot?.job.boot_id}),
  onPolicy:active=>{
    $('automatic-beacon-settings').hidden=active;
    $('standalone-frequency-form').hidden=active;
  },
  run:fn=>editorAction('gray-line',fn),
  afterSave:()=>refresh(),onError:error=>radioSettingsError(error,'gray-line')
});
const ntpTimeoutEditor = globalThis.WsprryNtpTimeout && $('ntp-timeout-minutes') ? WsprryNtpTimeout.create({
  input:$('ntp-timeout-minutes'),read:$('ntp-timeout-read'),save:$('ntp-timeout-save'),discard:$('ntp-timeout-discard'),adopt:$('ntp-timeout-adopt'),status:$('ntp-timeout-status'),
  run:fn=>editorAction('timeout',fn),
  exchange:(method,body,match)=>api('ntp-timeout',method,body,match),
  expectedTarget:()=>({device_id:localIdentity?.device_id || operationsTarget?.device_id || hostnameState?.target.device_id,boot_id:snapshot?.job.boot_id}),
  onError:error=>radioSettingsError(error,'timeout'),
  afterSave:()=>refresh()
}) : null;
const calibrationEditor = globalThis.WsprryRfCalibration && $('rf-manual-ppm') ? WsprryRfCalibration.create({
  input:$('rf-manual-ppm'),mode:$('rf-calibration-mode'),read:$('rf-calibration-read'),save:$('rf-calibration-save'),discard:$('rf-calibration-discard'),adopt:$('rf-calibration-adopt'),status:$('rf-calibration-status'),
  run:fn=>editorAction('calibration',fn),
  expectedTarget:()=>({device_id:localIdentity?.device_id || operationsTarget?.device_id || hostnameState?.target.device_id,boot_id:snapshot?.job.boot_id}),
  exchange:async (method,body,match)=>{if (!WsprryRfCalibration.supported(capabilities?.rf_calibration)) throw new Error('Calibration configuration is unsupported.'); return api('rf-calibration',method,body,match);},
  onError:error=>radioSettingsError(error,'calibration'),
  afterSave:()=>requireReadback()
}) : null;
const timingEditor = globalThis.WsprryAmplifierTiming && $('amplifier-lead-ms') ? WsprryAmplifierTiming.create({
  lead:$('amplifier-lead-ms'),tail:$('amplifier-tail-ms'),read:$('amplifier-timing-read'),save:$('amplifier-timing-save'),discard:$('amplifier-timing-discard'),adopt:$('amplifier-timing-adopt'),status:$('amplifier-timing-status'),
  run:fn=>editorAction('amplifier-timing',fn),
  expectedTarget:()=>({scope:'member',device_id:localIdentity?.device_id || operationsTarget?.device_id,boot_id:snapshot?.job.boot_id}),
  exchange:async(method,body,match)=>{if(!WsprryAmplifierTiming.supported(capabilities?.amplifier_timing))throw Error('Amplifier timing is unsupported by this firmware.');return api('amplifier-timing',method,body,match);},
  afterSave:async result=>{
    if(result) await reconcileConfirmedSettings(result,result.data.target,'Amplifier config saved. Restart the Pico to activate it.');
    await refresh();
  },
  configuration:{changed:amplifierPinsChanged,ready:()=>writeState==='ready' && !!currentConfig,save:()=>saveRadioPins(true)}
}) : null;
const filterEditor = globalThis.WsprryFilters ? WsprryFilters.mount($('filter-selector-controls'), {
  run:fn=>editorAction('filter-selector',fn),
  expectedTarget:()=>({scope:'member',device_id:localIdentity?.device_id || operationsTarget?.device_id,boot_id:snapshot?.job.boot_id}),
  exchange:async(method,body,match)=>{if(!WsprryFilters.supported(capabilities?.filter_selector))throw Error('Automatic filter selectors are unavailable on this firmware.');return api('filter-selector',method,body,match);},
  onRead:value=>{filterSaved=value.saved;lockPins();},
  afterSave:async result=>{await reconcileConfirmedSettings(result,result.data.target,'Selectors saved. Restart explicitly to activate them.');await refresh();}
}) : null;
if ($('gpio-drive-form')) $('gpio-drive-form').onsubmit = event => event.preventDefault();
const driveEditor = globalThis.WsprryGpioDrive && $('gpio-drive-select') ? WsprryGpioDrive.create({
  select:$('gpio-drive-select'),read:$('gpio-drive-read'),save:$('gpio-drive-save'),discard:$('gpio-drive-discard'),status:$('gpio-drive-status'),saveDraft:$('gpio-drive-save-draft'),applyDraft:$('gpio-drive-apply-draft'),draftStatus:$('gpio-drive-draft-status'),
  run:fn=>editorAction('drive',fn),
  exchange:async (method,body,match,resource = 'gpio-drive')=>{if (!WsprryGpioDrive.supported(capabilities?.gpio_drive)) throw new Error('This firmware does not advertise supported drive configuration.'); return api(resource,method,body,match);},
  onError:error=>radioSettingsError(error,'drive'),
  afterSave:()=>{requireReadback();}

}) : null;
let savedProgress = null, progressEpoch = 0, progressEditSerial = 0;
const progressEdits = new Map();
const progressUI = globalThis.WsprryPicoSavedProgress;
function supportsProgress() {
  const d = capabilities?.saved_progress;
  if (d === undefined) return false;
  if (!WsprryControl.supported('saved_progress',d) || !progressUI)
    throw new Error('Unknown saved-progress support. Your edits are preserved.');
  return true;
}
function progressUnit(control) {
  const station = {'consumer-callsign':'callsign','consumer-locator':'locator','consumer-power':'power_dbm'};
  if (station[control.id]) return station[control.id];
  const name = control.name;
  if (['rf_gp','button_gp','amplifier_gp','amplifier_active_high','indicator','indicator_gp','indicator_active_high'].includes(name)) return 'pins';
  if (['ssid','password'].includes(name)) return 'wifi';
  return name === 'expiry' ? 'expires_utc_s' : name;
}
function progressInputs(unit,station = false) {
  const f=$('config').elements;
  if (station) return [$('consumer-'+(unit==='power_dbm'?'power':unit))].filter(Boolean);
  const names=unit==='wifi' ? ['ssid','password'] : unit==='pins' ? ['rf_gp','button_gp','amplifier_gp','amplifier_active_high','indicator','indicator_gp','indicator_active_high'] : [unit==='expires_utc_s'?'expiry':unit];
  return names.map(name=>f[name]).filter(Boolean);
}
function editedProgress(event) {
  if (!event?.target) return;
  const unit = progressUnit(event.target);
  if (progressUI?.names.includes(unit)) {
    progressEdits.set(unit,++progressEditSerial);
    const message = $('progress-error-' + (event.target.id?.startsWith('consumer-') ? 'station-' : 'settings-') + unit);
    if (message) {message.textContent='Unsaved edit.';message.classList.toggle('error',false);for (const input of progressInputs(unit,event.target.id?.startsWith('consumer-'))) input.setAttribute?.('aria-invalid','false');}
  }
}
function checkedProgress(result, acknowledgement = false) {
  if (!result.revision || !progressUI?.valid(result.data,acknowledgement) ||
      result.data.target.boot_id !== snapshot?.job.boot_id ||
      localIdentity && result.data.target.device_id !== localIdentity.device_id) {
    requireReadback(); const error = new Error('Saved progress is unconfirmed. Your edits are preserved; read saved settings before another save.');
    error.unconfirmed = true; throw error;
  }
  return result;
}
function showProgress() {
  if (!savedProgress) return;
  const text = progressUI.summary(savedProgress.data);
  for (const id of ['progress-station-status','progress-engineering-station-status']) if ($(id)) $(id).textContent = text;
  $('save-config').textContent = 'Save WSPR configuration';
  if ($('save-station-progress')) $('save-station-progress').textContent = 'Save valid station fields';
  $('apply-progress').hidden = false;
  $('apply-progress').disabled = writeState !== 'ready' || !currentConfig || !['schedules','expires_utc_s'].some(key=>Object.hasOwn(savedProgress.data.fields,key));
  for (const domain of ['station','network']) {
    $('apply-engineering-' + domain + '-progress').hidden = Boolean(radio);
    $('apply-engineering-' + domain + '-progress').disabled = writeState !== 'ready' || savedProgress.data.draft_revision === '0' || !savedProgress.data.apply_domains[domain];
    $('save-engineering-' + domain + '-progress').textContent = 'Save valid ' + domain + ' fields';
  }
  $('apply-station-progress').hidden = !radio;
  $('apply-station-progress').disabled = writeState !== 'ready' || savedProgress.data.draft_revision === '0' || !savedProgress.data.station_complete || !savedProgress.data.wspr_plan?.supported;
  $('settings-save-help').textContent = 'Save valid fields as progress, then explicitly apply saved settings. Incomplete drafts do not replace applied settings. Network and pin application can need a restart.';
  $('initial-config').textContent = 'Apply complete saved progress';
}
async function readProgress(fillDraft = false) {
  if (!supportsProgress()) return null;
  const epoch = ++progressEpoch;
  const result = checkedProgress(await api('progress'));
  if (epoch !== progressEpoch) throw new Error('Saved-progress read was superseded. Your edits are preserved.');
  savedProgress = result;
  if (fillDraft && !progressEdits.size && !consumerSetupDirty) {
    const f = $('config').elements, v = result.data.fields;
    for (const key of ['callsign','locator','power_dbm']) {
      f[key].value = stationEntry(result.data,key);
      if (radio) $('consumer-' + (key === 'power_dbm' ? 'power' : key)).value = stationEntry(result.data,key);
    }
    if (Object.hasOwn(v,'schedules')) f.schedules.value = Array.isArray(v.schedules) ? v.schedules.map(x=>`${x.period_s} / ${x.phase_s}`).join('\n') : '';
    if (Object.hasOwn(v,'expires_utc_s')) f.expiry.value = v.expires_utc_s ? new Date(v.expires_utc_s*1000).toISOString().slice(0,19) : '';
    utcEditors.forEach(editor=>editor.sync());
    // Pin fields use their independent hardware readback, never a radio draft.
    if (!radio && Object.hasOwn(v,'ntp_ipv4')) f.ntp_ipv4.value = v.ntp_ipv4 ?? '';
    if (!radio && v.wifi) f.ssid.value = v.wifi.ssid;
  }
  showProgress(); return result;
}
function fieldOutcome(unit,value,station,newer = false) {
  const f = $('config').elements;
  const input = station ? $('consumer-' + (unit === 'power_dbm' ? 'power' : unit)) :
    unit === 'pins' ? f.rf_gp : unit === 'wifi' ? f.ssid : unit === 'expires_utc_s' ? f.expiry : f[unit];
  if (!input) return;
  const id = 'progress-error-' + (station ? 'station-' : 'settings-') + unit;
  let message = $(id);
  if (!message) { message = document.createElement('small'); message.id = id; message.className = 'field-result'; (unit === 'enabled' ? input.closest('label') : input).insertAdjacentElement('afterend',message); }
  for (const field of progressInputs(unit,station)) {
    field.setAttribute('aria-describedby',[...new Set([...(field.getAttribute('aria-describedby') || '').split(' '),id].filter(Boolean))].join(' '));
    field.setAttribute('aria-invalid',String(!newer && value === 'invalid'));
  }
  message.textContent = progressUI.fieldOutcomeText(unit,value,newer);
  message.classList.toggle('error',value === 'invalid');
}
async function saveProgressFields(fields,station = false,output) {
  if (!Object.keys(fields).length) throw new Error('Edit a field before saving progress.');
  if (!savedProgress || writeState !== 'ready' || savedProgress.revision !== revision) throw new Error('Read and review saved settings before saving progress.');
  const edits = new Map(progressEdits), target = savedProgress.data.target;
  const body = {schema:'progress',target,request_id:requestId(),fields};
  const epoch = ++progressEpoch;
  const result = checkedProgress(await api('progress/update','POST',body,revision),true);
  if (epoch !== progressEpoch || !progressUI.confirms(result.data,body)) {
    requireReadback(); const e = new Error('Save result unconfirmed. Your edits are preserved. Read saved settings before sending another save.');e.unconfirmed=true;throw e;
  }
  savedProgress = {data:{...result.data},revision:result.revision};
  delete savedProgress.data.outcomes; delete savedProgress.data.request_id;
  revision = result.revision;
  saveAttempt = null;
  if (savedReadback) {
    savedReadback.progress = savedProgress.data;
    savedReadback.revision = revision;
    $('saved-readback').textContent = JSON.stringify({saved_config:savedReadback.config,saved_progress:savedProgress.data,application_at_last_read:savedReadback.application},null,2);
    showDraftComparison();
  }
  for (const [key,value] of Object.entries(result.data.outcomes)) {
    if (progressEdits.get(key) !== edits.get(key)) {
      fieldOutcome(key,value,station,true);
    } else {
      fieldOutcome(key,value,station);
      if (value !== 'invalid') progressEdits.delete(key);
    }
  }
  engineeringStationDirty = ['callsign','locator','power_dbm'].some(k=>progressEdits.has(k));
  engineeringNetworkDirty = ['wifi','ntp_ipv4'].some(k=>progressEdits.has(k));
  consumerSetupDirty = consumerNetworkDirty || (Boolean(radio) && engineeringStationDirty);
  dirty = progressEdits.size > 0;
  showProgress();
  const newer = Object.keys(fields).filter(k=>progressEdits.has(k) && progressEdits.get(k)!==edits.get(k));
  const text = progressUI.outcomeText(result.data.outcomes) + (newer.length ? ' Newer edits remain unsaved: ' + newer.map(k=>progressUI.labels[k]).join(', ') + '.' : '') + ' ' + progressUI.summary(result.data);
  $(output || (station ? 'progress-station-status' : 'progress-settings-status')).textContent = text;
  notice(text,Object.values(result.data.outcomes).includes('invalid'));
  return result.data.outcomes;
}
function progressNumber(text) {
  const value = Number(text);
  return text !== '' && Number.isInteger(value) && value >= 0 && value <= 2147483647 ? value : text;
}
function stationProgressEdits() {
  const fields = {};
  for (const key of ['callsign','locator','power_dbm']) if (progressEdits.has(key)) {
    const text = $('consumer-' + (key === 'power_dbm' ? 'power' : key)).value.trim();
    fields[key] = text === '' ? null : key === 'power_dbm' ? progressNumber(text) : text.toUpperCase();
  }
  return fields;
}
async function saveConfigProgress(domain = 'radio') {
  const f = $('config').elements, fields = {};
  for (const key of progressEdits.keys()) {
    if ((['callsign','locator','power_dbm'].includes(key) ? 'station' : ['wifi','ntp_ipv4'].includes(key) ? 'network' : key==='pins' ? 'pins' : 'radio') !== domain) continue;
    if (radio && ['callsign','locator','power_dbm','wifi','ntp_ipv4'].includes(key)) continue;
    if (key === 'pins') fields.pins = readPins();
    else if (key === 'wifi') fields.wifi = {ssid:f.ssid.value,password:f.password.value || null};
    else if (key === 'schedules') fields.schedules = f.schedules.value.trim() === '' ? [] : f.schedules.value.trim().split('\n').map(line=>{
      if (!/^\s*\d+\s*\/\s*\d+\s*$/.test(line)) return line;
      const [period_s,phase_s] = line.split('/').map(v=>progressNumber(v.trim()));return {period_s,phase_s};
    });
    else if (key === 'expires_utc_s') fields[key] = f.expiry.validity?.badInput ? 'invalid' : f.expiry.value ? progressNumber(String(utcFieldMs(f.expiry)/1000)) : 0;
    else if (['callsign','locator','power_dbm','ntp_ipv4'].includes(key)) {
      const text = f[key].value.trim();
      fields[key] = key === 'power_dbm' && f[key].validity?.badInput ? 'invalid' : text === '' ? null : key === 'power_dbm' ? progressNumber(text) : key === 'ntp_ipv4' ? text : text.toUpperCase();
    }
  }
  const outcomes = await saveProgressFields(fields,false,domain === 'radio' ? 'progress-settings-status' : 'progress-engineering-' + domain + '-status');
  if (outcomes.wifi && outcomes.wifi !== 'invalid') clearPassword('config-password');
}

function validWsprPlan(p) {
  if (!p || Object.keys(p).sort().join(',') !== 'alternate_callsign,frame_types,frames,rationale,schema,slot_separation_s,supported,type2_ambiguous' ||
      p.schema !== 'wspr-plan' || typeof p.supported !== 'boolean' || typeof p.type2_ambiguous !== 'boolean' ||
      !Array.isArray(p.frame_types) || !Number.isInteger(p.frames) || p.frames !== p.frame_types.length ||
      p.slot_separation_s !== 120 || typeof p.rationale !== 'string' || p.rationale.length < 1 || p.rationale.length > 512) return false;
  if (p.supported ? !['type1','type2','type3','type2,type3'].includes(p.frame_types.join(',')) : p.frames !== 0) return false;
  return p.type2_ambiguous ? p.supported && p.frame_types[0] === 'type2' && typeof p.alternate_callsign === 'string' &&
    p.alternate_callsign.length <= 12 && /^[A-Z0-9]+\/[A-Z0-9]+$/.test(p.alternate_callsign) : p.alternate_callsign === null;
}
let hostnameState = null, hostnameDraft = false, hostnameUncertain = false, hostnameReviewReady = false;
let hostnameCopyReadback = null, hostnameCopyAttempt = null, hostnameCopyPending = false;
let hostnameCopyKey = '', hostnameCopyEpoch = 0, hostnameCopyUrl = '';
let reconnectEpoch = 0, reconnectRunning = false, restartSent = false;
let returnReceipt = null;
async function readApplication() {
  if (!WsprryControl.supported('application_resources',capabilities?.application_resources)) throw new Error('The Pico application resources are unsupported. Your draft is preserved.');
  const result = await api('application');
  if (Object.keys(result.data).sort().join(',') !== 'capabilities,hardware,reboot_required,recurrence,schema,station,target,wspr_plan' ||
      result.data.schema !== 'application' ||
      (result.data.wspr_plan !== null && !validWsprPlan(result.data.wspr_plan)) ||
      result.data.capabilities?.station_encoding !== 'wspr_type123_auto')
    throw new Error('The Pico control contract is unsupported. Update both applications; your draft is preserved.');
  return result;
}
async function reviewWspr(station) {
  const result = await api('wspr-plan','POST',station);
  const plan = result.data;
  if (!validWsprPlan(plan)) throw new Error('The Pico did not confirm the WSPR plan. Your draft is preserved.');
  if (!plan.supported) throw new Error(plan.rationale);
}
function checkedConfig(result, allowNull = true) {
  if (!Object.hasOwn(result.data,'config') || !validSavedConfig(result.data.config) || !allowNull && result.data.config === null || !result.revision) {
    requireReadback(); const e = new Error('Saved settings response is malformed; your draft is preserved'); e.unconfirmed=true; throw e;
  }
  return result.data.config;
}
function renderSettingsRecovery() {
  const visible = settingsRecoveryNeeded || settingsReviewRequested;
  $('saved-settings').hidden = !visible;
  $('recovery-reveal').hidden = !visible;
  $('settings-recovery-access').hidden = !visible || controlsUnlocked();
  $('review-saved').hidden = writeState !== 'review' || !savedReadback;
  $('saved-readback-details').hidden = writeState !== 'review' || !savedReadback;
  $('read-saved').textContent = writeState === 'review' ? 'Read saved settings again' : 'Review saved settings';
  $('read-saved').classList.toggle('primary',writeState !== 'review');
  $('review-saved').classList.toggle('primary',true);
}
function showSettingsRecovery(required = false) {
  if (required) settingsRecoveryNeeded = true;
  settingsReviewRequested = true;
  if (required && savedReadback && writeState === 'review') $('saved-readback-details').open = true;
  if (!$('save-reconcile-status').textContent)
    $('save-reconcile-status').textContent = 'Read the Pico’s saved settings to compare them with your entries. Reading does not save or discard edits.';
  renderSettingsRecovery();
}
function requireReadback(showRecovery = true, reveal = showRecovery) {
  if (saveAttempt) saveAttempt.reviewRequired = true;
  writeState = 'readback'; revision = ''; savedReadback = null;
  $('saved-readback-details').hidden = true;
  $('saved-active-status').textContent = '';
  if (showRecovery) settingsRecoveryNeeded = true;
  if (settingsRecoveryNeeded)
    $('save-reconcile-status').textContent = 'Review saved settings before another save. Your browser edits are preserved; no save has been repeated.';
  else $('save-reconcile-status').textContent = '';
  renderSettingsRecovery();
  if (showRecovery && reveal) globalThis.WsprryPicoSections?.recovery();
}
function showDraftComparison() {
  const output = $('draft-comparison');
  if (!savedReadback) return;
  const f = $('config').elements, c = savedReadback.config, p = savedReadback.progress;
  const draftPins = pinChoices ? readPins() : undefined;
  const value = x => x === undefined ? 'Not observed' : x === null ? 'Cleared / unset' : x === '' ? 'Empty' : String(x);
  const schedules = x => Array.isArray(x) ? x.map(s=>`${s.period_s} / ${s.phase_s}`).join('\n') : x;
  const beaconField = $('automatic-beacon-controls')?.querySelector('[data-gps="daylight"]');
  const beaconLabel = policy => Array.from(beaconField.options).find(option=>option.value===policy)?.textContent;
  const expiry = x => x === undefined || x === null ? x : x ? new Date(x*1000).toISOString().slice(0,19) : '';
  // Sparse omission inherits complete saved settings; explicit null masks them.
  const progress = (key, saved) => !p ? undefined : Object.hasOwn(p.fields,key) ? p.fields[key] : saved;
  const member = (object, key) => object === null ? null : object?.[key];
  const rows = [];
  let matching = 0;
  const row = (group,label,draft,progressValue,saved) => {
    const values = [draft,progressValue,saved].map(value);
    if (values[0] === values[2] && (!p || values[1] === values[2])) { ++matching; return; }
    rows.push({group,label,values});
  };
  for (const [key,label] of [['callsign','Callsign'],['locator','Grid locator'],['power_dbm','Reported WSPR power (dBm)']])
    row('Station identity',label,radio ? $('consumer-'+(key === 'power_dbm' ? 'power' : key)).value : f[key].value,p?.station?.[key],c?.station?.[key]);
  row('Wi-Fi','Wi-Fi network',radio ? $('consumer-ssid').value : f.ssid.value,member(progress('wifi',c?.wifi),'ssid'),c?.wifi?.ssid);
  row('Wi-Fi','Time server',radio ? $('consumer-time-server').value : f.ntp_ipv4.value,progress('ntp_ipv4',c?.wifi?.ntp_ipv4),c?.wifi?.ntp_ipv4);
  row('Schedules and pins','Schedules (interval / offset, seconds)',f.schedules.value,schedules(progress('schedules',c?.schedules)),schedules(c?.schedules));
  row('Schedules and pins','Schedule expiry (UTC)',f.expiry.value,expiry(progress('expires_utc_s',c?.expires_utc_s)),expiry(c?.expires_utc_s));
  if (beaconField) {
    const saved = c === null ? null : beaconLabel(c?.gps?.daylight ?? WsprryGps.defaults.daylight);
    row('Schedules and pins','Automatic beacon schedule',beaconLabel(beaconField.value),saved,saved);
  }
  for (const [key,label] of [['engine','RF engine'],['i2c_pair','I²C pair'],['rf_gp','RF GPIO'],['button_gp','Button GPIO'],['amplifier_gp','Amplifier GPIO'],['amplifier_active_high','Amplifier active-high'],['indicator','TX LED'],['indicator_gp','External LED Pin'],['indicator_active_high','LED active-high']]) {
    if (key === 'amplifier_active_high' && !supportsAmplifier()) continue;
    row('Schedules and pins',label,member(draftPins,key),member(progress('pins',c?.pins),key),c?.pins?.[key]);
  }
  const node = (tag,text) => { const element=document.createElement(tag);element.textContent=text;return element; };
  output.replaceChildren();
  output.append(node('p',rows.length ? `${rows.length} fields differ. ${matching} fields match the complete saved settings${p ? ' and effective saved progress' : ''}.` : `${matching} fields match. No differences in these fields.`));
  for (const group of ['Station identity','Wi-Fi','Schedules and pins']) {
    const fields=rows.filter(row=>row.group===group);
    if (!fields.length) continue;
    const section=node('div','');section.className='comparison-group';section.append(node('h3',group));
    for (const {label,values} of fields) {
      section.append(node('h4',label));
      const list=node('dl','');list.className='comparison-values';
      for (const [index,title] of [[0,'Browser draft:'],[1,'Saved progress:'],[2,'Complete saved settings:']]) {
        if (index===1 && (!p || values[1]===values[2])) continue;
        const pair=node('div','');pair.append(node('dt',title),node('dd',values[index]));list.append(pair);
      }
      section.append(list);
    }
    output.append(section);
  }
  // Never copy password text into comparison markup, including revealed inputs.
  if (radio ? $('consumer-password').value : f.password.value)
    output.append(node('p','A new Wi-Fi password is entered in this browser. Password values are hidden from this comparison.'));
  output.append(node('p',(p ? 'Omitted progress fields use the complete saved settings; cleared fields remain distinct.' : 'Saved progress was not observed.') + ' GPIO drive, carrier calibration and the NTP timeout have separate readback controls.'));
}
async function readSavedKeepingDraft(showRecovery = true, reveal = showRecovery) {
  requireReadback(showRecovery,reveal);
  const before = await readApplication();
  const saved = await api('config');
  const progress = await readProgress();
  const config = checkedConfig(saved), after = await readApplication();
  if (progress && progress.revision !== saved.revision) throw new Error('Saved progress changed during readback');
  if (!before.data.target || JSON.stringify(before.data.target) !== JSON.stringify(after.data.target) ||
      before.revision !== saved.revision || after.revision !== saved.revision) throw new Error('Pico context or saved revision changed during readback');
  savedReadback = {target:after.data.target,revision:saved.revision,config,progress:progress?.data || null,application:after.data};
  showDraftComparison();
  $('saved-readback').textContent = JSON.stringify({saved_config:config,saved_progress:progress?.data || null,application_at_last_read:after.data},null,2);
  $('saved-readback').hidden = false; writeState = 'review';
  $('saved-readback-details').hidden = false;
  if (showRecovery) $('saved-readback-details').open = true;
  const h = after.data.hardware;
  const pins = p => p === null || !p ? 'Unknown / unavailable' : `${p.engine==='i2c' ? 'Si5351, I²C pair '+p.i2c_pair : 'RF GP'+p.rf_gp}; switch ${p.button_gp === null ? 'disabled' : 'GP' + p.button_gp}; indicator ${p.indicator}; amplifier ${p.amplifier_gp === null ? 'disabled' : 'GP' + p.amplifier_gp + (p.amplifier_active_high === false ? ' active-low' : ' active-high')}`;
  $('saved-active-status').textContent = `Saved pins: ${pins(h?.saved)}. Active pins: ${pins(h?.active)}. ` +
    (h?.pending_restart === true ? 'Saved pins require restart. ' : h?.pending_restart === false ? 'No pin restart is pending. ' : 'Restart requirement is unconfirmed. ') +
    (h?.storage_healthy === false ? 'Storage fault. ' : '') + (h?.application_error ? `Application fault: ${h.application_error}. ` : '') +
    (after.data.station?.storage_healthy === false ? 'Station storage fault.' : '');
  $('save-reconcile-status').textContent = 'Compare your entries with the saved values below, then confirm your review. Reading these settings has not saved your edits.';
  renderSettingsRecovery();
}
async function reconcileConfirmedSettings(result,target,message) {
  // Only adopt the exact revision acknowledged by this explicit save. A later
  // writer or changed boot still needs the operator's saved-state review.
  const earlierReviewRequired = saveAttempt?.reviewRequired === true;
  try {
    await readSavedKeepingDraft(false);
    if (earlierReviewRequired) {
      showSettingsRecovery(true);
      $('save-reconcile-status').textContent = 'The save succeeded. An earlier settings save still needs review; review the current saved settings before another save. Your edits are preserved.';
      return false;
    }
    if (savedReadback.revision !== result.revision || JSON.stringify(savedReadback.target) !== JSON.stringify(target)) {
      showSettingsRecovery(true);
      $('save-reconcile-status').textContent = 'The save succeeded, but the Pico or its saved settings changed afterward. Review the current saved settings before another save. Your edits are preserved.';
      return false;
    }
    revision = savedReadback.revision; currentConfig = savedReadback.config; writeState = 'ready';
    saveAttempt = null; settingsRecoveryNeeded = settingsReviewRequested = false;
    $('save-reconcile-status').textContent = '';
    renderSettingsRecovery();
    return true;
  } catch (_) {
    requireReadback();
    $('save-reconcile-status').textContent = 'The save succeeded, but current settings could not be read back. Choose Review saved settings, then confirm your review before another save. Your edits are preserved.';
    return false;
  }
}
function readSetupReceipt(hash) {
  if (typeof hash !== 'string' || !hash.startsWith('#save=') || hash.length > 512) return null;
  try {
    const v = JSON.parse(decodeURIComponent(hash.slice(6)));
    if (!v || typeof v !== 'object' || Object.keys(v).sort().join(',') !== 'device,digest,generation,kind' ||
        !['network','station'].includes(v.kind) || typeof v.device !== 'string' || !/^[0-9a-f]{32}$/.test(v.device) ||
        typeof v.digest !== 'string' || !/^[0-9a-f]{64}$/.test(v.digest) || typeof v.generation !== 'string' ||
        !/^[1-9][0-9]{0,19}$/.test(v.generation) || BigInt(v.generation) > 0xffffffffffffffffn) return null;
    return {...v,sent:true};
  } catch (_) { return null; }
}
let consumerAttempt = radio ? readSetupReceipt(globalThis.location?.hash) : null, consumerSetupDirty = false, consumerNetworkDirty = false;
let setupResultKind = consumerAttempt?.kind || null;
function renderSetupResult() {
  const kind = consumerAttempt?.kind || setupResultKind;
  const pending = Boolean(consumerAttempt);
  const panel = $('consumer-setup');
  panel.hidden = !radio || !kind;
  if (kind) {
    const host = $(kind === 'network' ? 'network-save-result' : 'station-save-result');
    if (panel.parentElement !== host) host.append?.(panel);
  }
  $('consumer-save-recovery').hidden = !pending;
  $('setup-recovery-access').hidden = !pending || controlsUnlocked();
  $('setup-result-reveal').hidden = !pending;
  $('setup-result-reveal').href = kind === 'network' ? '/wifi-host#wifi-settings' : '/station#station-identity';
  $('setup-result-reveal').textContent = kind === 'network' ? 'Check Wi-Fi save' : 'Check station save';
  const n = snapshot?.network;
  $('consumer-return').hidden = !pending || kind !== 'network';
  if (pending && kind === 'network')
    $('consumer-return').textContent = n?.ipv4 && n.ipv4 !== '0.0.0.0'
      ? 'If the Pico reconnected, open http://' + (n.configured_hostname || n.ipv4) + '/ or http://' + n.ipv4 + '/ on the saved Wi-Fi, then unlock controls to check the save.'
      : 'Reconnect to the saved Wi-Fi and open the Pico’s current address, then unlock controls to check the save.';
}

function setupReceiptHash() {
  if (!consumerAttempt) return '';
  const {kind,device,generation,digest} = consumerAttempt;
  return '#save=' + encodeURIComponent(JSON.stringify({kind,device,generation,digest}));
}
function updateSetupReceipt() {
  const hash = setupReceiptHash();
  if (hash || location.hash.startsWith('#save='))
    try { history.replaceState(history.state,'',location.pathname + location.search + hash); } catch (_) {}
  const hostname = snapshot?.network.configured_hostname;
  const usable = typeof hostname === 'string' && /^[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\.local$/.test(hostname);
  $('consumer-resume').hidden = !hash || !usable;
  if (hash && usable) $('consumer-resume').href = 'http://' + hostname + '/' + hash;
  renderSetupResult();
}
const notice = (text, error = false) => { $('notice').hidden = !text; $('notice').textContent = text; $('notice').classList.toggle('error', error); };
async function api(path, method = 'GET', body, etag, timeout = 30000, frequencyObservation = false) {
  if(['unknown','unavailable'].includes(accessCarrier)) throw new Error('Identify this connection with Refresh before using controls');
  if(accessClosing || localLocked && localIdentity && !radio) throw new Error('Controls are locked in this browser. An earlier request may already have been accepted; read back before repeating it.');
  if (method !== 'GET' && nativeStopUnknown) throw new Error('Read stop status before another change. The earlier stop is unconfirmed.');
  if (method !== 'GET' && !controlsUnlocked()) { const e=new Error('Unlock controls before changing the Pico.'); e.local=true; throw e; }
  if (method !== 'GET') body = {...(body || {}),contract:WsprryControl.contract};
  const requestEpoch=accessEpoch;
  if ((returnReceipt || consumerAttempt) && localIdentity) checkReturningDevice(localIdentity.device_id);
  const headers = {};
  if (localIdentity) headers['X-WsprryPico-Session'] = session;
  if (method !== 'GET') Object.assign(headers, {'Content-Type':'application/json','X-WsprryPico-Request':'1'});
  if (etag) headers['If-Match'] = etag;
  let response;
  const settingWrite = method !== 'GET' && ['config/update','schedules','station','hardware','progress/update','progress/apply'].includes(path);
  if (settingWrite) {
    frequencyEditor?.invalidate();
    if (writeState !== 'ready' || !revision) throw new Error('Read and review saved settings before a new save');
    // Bounded context; credentials are never retained in the attempt record.
    const intended = JSON.parse(JSON.stringify(body));
    for (const config of [intended,intended.config,intended.fields]) if (config?.wifi) config.wifi.password = null;
    saveAttempt = {target:localIdentity ? {...localIdentity} : snapshot?.job.boot_id,path,revision:etag,intended,sent:true};
  }
  try {
    const selected = {path,body};
    response = radio ? await (method==='GET' && (!radio.authenticated || WsprryControl.publicResources.includes(selected.path)) ? radio.publicRead(selected.path,timeout) : radio.request(selected.path,method,selected.body,etag,timeout)) :
      await fetch(WsprryControl.prefix + selected.path, {method, headers, body: selected.body === undefined ? undefined : JSON.stringify(selected.body), signal: AbortSignal.timeout(timeout), cache:'no-store'});
  } catch (error) {
    if (error.local) { if (saveAttempt) saveAttempt.sent=false; throw error; }
    error.unconfirmed = true;
    if (settingWrite) requireReadback();
    markTitleStale();
    clearConsole('Request outcome unconfirmed. Read fresh status; no action was repeated.');
    snapshot = null; $('state').textContent = 'Unknown · request unconfirmed';
    $('output').textContent = 'Unknown'; $('job-progress').textContent = 'Progress unavailable · request unconfirmed'; controls(false);
    if (radio && !radio.authenticated) { localAuthenticated = false; $('local-login').hidden = false; $('local-logout').hidden = true; $('local-status').textContent = 'Session ended or unconfirmed. Log in again; your draft is preserved.'; }
    throw error;
  }
  if(accessClosing) {
    if(settingWrite) requireReadback();
    throw Object.assign(new Error('Controls locked while the request was in flight. Its outcome may require readback; no action was repeated.'),{unconfirmed:true});
  }
  let data;
  try {
    data = path.startsWith('udp-logging') && typeof response.text === 'function' ? WsprryUdp.parseJson(await response.text(),4096) : await response.json();
    if (!data || typeof data !== 'object' || Array.isArray(data)) throw new Error('Invalid API response');
    if (response.ok) {
      if (data.contract !== WsprryControl.contract) throw new Error('The Pico control contract is unsupported. Update both applications; your draft is preserved.');
      if (path==='capabilities' && !WsprryControl.validCapabilities(data)) throw new Error('The Pico capabilities are malformed or unsupported. Your draft is preserved.');
      delete data.contract;
    }
  } catch (error) {
    if (settingWrite) requireReadback();
    error.unconfirmed = true; throw error;
  }
  if(accessClosing || requestEpoch!==accessEpoch) {
    if(settingWrite) requireReadback();
    throw Object.assign(new Error('Controls changed while reading the response. The request outcome needs fresh readback; no action was repeated.'),{unconfirmed:true});
  }
  if (!response.ok || data.ok === false) {
    const code = typeof data.error === 'string' ? data.error : data.error?.code;
    const explanation = {
      storage_fault:'Settings storage could not be verified. Resolve storage health before another save',
      busy:'The transmitter is occupied or its output is not confirmed inactive. Check Transmitter status and wait for an idle, unowned Pico before saving',
      target_mismatch:'The Pico identity or boot changed. Read current saved settings and review the target before another save',
      invalid_config:'The complete settings candidate is invalid. Review the saved settings and the fields being saved',
      invalid_hardware_update:'The hardware save could not preserve unrelated settings. Read current saved settings and review them before another save',
      output_disable_failed:'Settings may already be saved, but output inhibition could not be verified. Review saved settings and use USB Console recovery before transmitting',
      invalid_gpio_drive:'Choose 2, 4, 8 or 12 mA for GPIO drive strength',
      standalone_frequency_required:'Choose and save a standalone WSPR frequency before enabling schedules',
      invalid_wspr_frequency:'Enter a whole WSPR dial frequency in Hz, without commas or decimals',
      frequency_not_allowed:'The requested frequency falls outside the engine limits or saved frequency permissions. Choose an allowed frequency',
      FREQUENCY_REJECTED:'A requested RF frequency or complete-job filter selection was refused. Review engine limits, frequency permissions and the declared selector ranges',
      revision_conflict:'Saved settings changed. Your edits are preserved. Read current saved settings and review them before a new save',
      precondition_failed:'Saved revision changed. Your edits are preserved. Read and review current saved settings',
      pin_conflict:`GP${data.gp} is already assigned to ${data.owner}; choose a different pin for ${data.role}`,
      invalid_gp:'Choose an exposed Pico GPIO from the listed options',
      unsupported_pin_adapter:'The selected pin adapter requires supported firmware and explicit capability negotiation',
      amplifier_view_required:'Read amplifier settings with an amplifier-aware client',
      message_length_limit_32:'Use at most 32 characters, including spaces',
      unsupported_message_character:'The message contains a character outside the supported Morse alphabet',
      message_has_no_marks:'Include at least one Morse character',
      message_duration_overflow:'The timing or repetition is too large to calculate a finite job',
      invalid_message_timing_or_repetition:'Use positive dot, dash and gap lengths and a finite repeat count',
      saved_settings_workspace_unavailable:'The Pico could not reserve memory for the save. The previous settings are intact',
      resource_exhausted:'The Pico has insufficient free memory for this request. Check status before retrying',
      consumer_setup_identity_required:'Change the saved station identity or Wi-Fi network through the setup pages',
      invalid_station:'Check the callsign, locator (A–R fields, two digits, optional A–X subsquare) and exact supported reported WSPR power',
      unsupported_station_encoding:'The Pico cannot encode this complete station. Check affix lengths, brackets and six-character locator requirements. Your draft is preserved'
    };
    if(localIdentity && !radio && response.status===401) { localAuthenticated=false; localLocked=true; clearPrivateStatus(); clearPasswords(); requireReadback(Boolean(saveAttempt)); controls(false); }
    let message = explanation[code] || code || 'Request rejected';
    if (code === 'saved_settings_too_large' && Number.isInteger(data.error.required_bytes) &&
        data.error.required_bytes > 1984 && data.error.required_bytes <= 32768 && data.error.available_bytes === 1984)
      message = 'These settings need '+data.error.required_bytes+' bytes. The journal holds 1,984 bytes. Shorten labels or remove unused ranges.';
    if (code === 'message_duration_limit_exceeded') message = 'Calculated duration: ' + durationText(BigInt(data.calculated_duration_ns)) + '. Maximum: ' + durationText(BigInt(data.max_job_duration_ns));
    if (code === 'message_event_limit_exceeded') message = data.calculated_events + ' events exceed the device limit of ' + data.max_events + '. Reduce repetition or use a simpler message';
    const error = new Error(message); error.code = code; error.serverResponse=true; throw error;
  }
  const observedRevision = response.headers.get('ETag');
  if (!frequencyObservation && !path.startsWith('consumer/') && observedRevision) frequencyEditor?.observeRevision(observedRevision);
  return {data, revision:observedRevision};
}
async function local(path, method = 'GET', body, timeout = 30000) {
  if(accessClosing && path!=='logout') throw new Error('Controls locked before this local request was submitted');
  if (returnReceipt && localIdentity) checkReturningDevice(localIdentity.device_id);
  const headers = {'X-WsprryPico-Session':session};
  if (method !== 'GET') Object.assign(headers, {'Content-Type':'application/json','X-WsprryPico-Request':'1'});
  const response = await fetch('/local/v1/' + path, {method, headers, body:body === undefined ? undefined : JSON.stringify(body), signal:AbortSignal.timeout(timeout), cache:'no-store'});
  const data = await response.json();
  if (!response.ok) { const error = new Error(data.error?.code || 'Local request rejected'); error.code = data.error?.code; throw error; }
  return data;
}
async function supplyPhoneTime() {
  const nonce = requestId();
  const common = {version:1,device_id:localIdentity.device_id,session_id:session,nonce};
  await local('time/challenge','POST',common);
  await local('time/submit','POST',{...common,utc_ns:(BigInt(Date.now())*1000000n).toString()});
}
async function discoverLocal() {
  if (radio) {

    $('local-heading').textContent = 'Radio access';
    $('local-password-label').textContent = 'Pico password';
    $('local-description').textContent = 'Enter the Pico password. By default, it is the Wi-Fi password saved on this Pico. Use your separate Pico password if you changed it. Your login stays in this tab and expires after inactivity.';
    try {
      localIdentity = await radio.identity();
      checkReturningDevice(localIdentity.device_id);
      pageIdentity.bind(localIdentity);
      await presentationTitle();
      $('local-status').textContent = 'Signed out. Enter the Pico password to log in.';
      notice('');

    } catch (error) { notice(error.message + '. Check the Pico address and your Wi-Fi connection, then reload.',true); }
    return true;
  }
  try {
    const response = await fetch('/local/v1/identity', {cache:'no-store', signal:AbortSignal.timeout(5000)});
    if (!response.ok) {
      if(response.status===404) { accessCarrier='certificate'; return false; }
      throw new Error('Local access discovery was refused');
    }
    localIdentity = await response.json();
    if(!/^[0-9a-f]{32}$/.test(localIdentity?.device_id)) throw new Error('Local access identity is malformed');
    accessCarrier='local';
    checkReturningDevice(localIdentity.device_id);

    pageIdentity.bind(localIdentity);
    $('local-status').textContent = 'Local access requires authentication.';
    try {
      const state = await local('status');
      if (state.control_session) session = state.control_session;
    } catch (_) { notice('Enter the local-access password to authorize this SoftAP browser.'); return true; }
    localAuthenticated = true; $('local-login').hidden = true;
    $('local-status').textContent = 'Local session authenticated.';
    if (localIdentity.surface === 'provisioned_preclock') {
      try { await supplyPhoneTime(); }
      catch (e) { notice('Local session authorized, but phone time was rejected: ' + e.message + '.', true); }
    }
    return true;
  } catch (error) { accessCarrier='unavailable'; localIdentity=null; notice(error.message+'. Control access could not be identified. Reload the page after checking the connection.',true); return true; }
}
function accessAuthenticated() {
  return !accessClosing && (radio ? localAuthenticated && radio.authenticated :
    localIdentity ? localAuthenticated && !localLocked : accessCarrier==='certificate');
}
function controlsUnlocked() { return !accessLoginPending && accessAuthenticated(); }
// Feedback eligibility is independent of native disabled state. It grants no access.
function authenticationLockApplies(node) {
  if(controlsUnlocked() || accessClosing || accessLoginPending || uiBusy() ||
     !['consumer','local'].includes(accessCarrier) || !localIdentity) return false;
  if(node===$('access-toggle'))return true;
  if(!online)return false;
  if(!node.closest('#station-settings-lock,#wifi-settings-lock') && node.id!=='restart' || node.readOnly)return false;
  // Do not explain hardware/ownership, unsupported, or uncertain-save locks as authentication.
  if(!snapshot || snapshot.job.owner_id!==null || snapshot.job.output_active!==false ||
     !['empty','complete','aborted','missed'].includes(snapshot.job.state))return false;
  if(node.closest('#message-settings') && (!capabilities?.message_limits || snapshot.standalone.reboot_required))return false;
  if(node.closest('#job-settings') && snapshot.standalone.reboot_required)return false;
  if(node.closest('#pin-settings,#amplifier-pin-settings') && !pinChoices)return false;
  if(node.closest('#amplifier-pin-settings') && !supportsAmplifier())return false;
  if(node.closest('#field-access-settings') && !WsprryControl.supported('field_access',capabilities?.field_access))return false;
  if(node.closest('#hostname-settings') && (!hostnameState?.writable || hostnameUncertain))return false;
  if(node.closest('#consumer-network-settings,#consumer-station-settings') && (consumerAttempt || hostnameState?.pending_restart))return false;
  if(node.closest('#logging-settings') && (!loggingSnapshot || loggingBusy))return false;
  if(node.closest('#pico-password-settings') && !picoPasswordState)return false;
  if(node.id==='restart')return !!capabilities?.features?.restart && !restartSent &&
    !Boolean(operationsSnapshot&&!operationsSnapshot.reset_allowed) && !!consoleObservedMs && Date.now()-consoleObservedMs<=15000;
  if(['hostname-save','hostname-default','hostname-review'].includes(node.id))return true;
  if(node.matches('[data-gps]'))return WsprryControl.supported('gps',capabilities?.gps);
  if(node.matches('[data-si]'))return WsprryControl.supported('si5351',capabilities?.si5351);
  if(node.closest('#filter-selector-controls') && !WsprryFilters.supported(capabilities?.filter_selector))return false;
  if(node.matches('.password-toggle')) {
    const input=$(node.getAttribute('aria-controls'));
    return !!input && !input.disabled && !input.readOnly;
  }
  if(node.type==='submit' && writeState!=='ready' && !node.closest('#consumer-network-settings'))return false;
  if(!node.disabled)return true;
  // Own-disabled actions retain their independent readback/feature admission.
  if(writeState!=='ready')return false;
  return ['save-config','save-pins','save-beacon-policy','start','message-minute','message-second'].includes(node.id) && !!currentConfig;
}
const lockedFeedback=globalThis.WsprryLockedControls?.create({eligible:authenticationLockApplies,lock:$('access-toggle')});
function controls(connected) {
  if(['unknown','unavailable'].includes(accessCarrier)) connected=false;
  if(accessClosing || localLocked && localIdentity && !radio) connected=false;
  if(radio&&!radio.authenticated) localAuthenticated=false;
  renderAccess();
  online = connected;
  const unlocked=controlsUnlocked();
  if(!unlocked) gpsEditor?.observation(null);
  if ($('field-access-settings')) $('field-access-settings').disabled = nativeStopUnknown || !unlocked || uiBusy() || !fieldTimeSupported();
  for (const id of ['station-settings-lock','wifi-settings-lock']) if($(id)) $(id).disabled=nativeStopUnknown || !unlocked || uiBusy();
  loggingControls();
  messageSchedulingControls();
  if ($('public-status-note')) $('public-status-note').hidden = true;
  calibrationEditor?.setAvailability(!!connected && !nativeStopUnknown && WsprryRfCalibration.supported(capabilities?.rf_calibration) && !!snapshot && (loadingSettings || snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state)));
  frequencyEditor?.setAvailability(!!connected && !nativeStopUnknown && WsprryStandaloneFrequency.supported(capabilities?.standalone_frequency) && !!snapshot && (loadingSettings || snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state)));
  driveEditor?.setPolicy(capabilities?.gpio_drive);
  driveEditor?.setAvailability(!!connected && !nativeStopUnknown && !!snapshot && (loadingSettings || snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state)));
  filterEditor?.setAvailability(!!connected && !nativeStopUnknown && !!snapshot && WsprryFilters.supported(capabilities?.filter_selector), !!connected && !nativeStopUnknown && controlsUnlocked() && !!snapshot && snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state));
  timingEditor?.setPolicy(capabilities?.amplifier_timing);
  timingEditor?.setAvailability(!!connected && !nativeStopUnknown && !!snapshot, !!connected && !nativeStopUnknown && controlsUnlocked() && !!snapshot && snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state));
  grayLineEditor?.setAvailability(!!connected && !nativeStopUnknown && !!snapshot && WsprryControl.supported('solar',capabilities?.solar), !!connected && !nativeStopUnknown && controlsUnlocked() && !!snapshot && snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state));
  ntpTimeoutEditor?.setAvailability(!!connected && !nativeStopUnknown && !!snapshot, !!snapshot && snapshot.job.owner_id === null && snapshot.job.output_active === false && ['empty','complete','aborted','missed'].includes(snapshot.job.state));
  $('refresh').disabled = uiBusy();
  const idle = online && unlocked && !nativeStopUnknown && snapshot && snapshot.job.owner_id === null && snapshot.job.output_active === false && !['armed','running','failed'].includes(snapshot.job.state);
  $('settings').disabled = uiBusy() || !idle;
  for (const area of ['station','network']) {
    $('engineering-' + area + '-form').hidden = Boolean(radio);
    $('engineering-' + area + '-settings').disabled = Boolean(radio) || uiBusy() || !idle || writeState !== 'ready';
    $('consumer-' + area + '-form').hidden = !radio;
  }
  $('save-config').disabled = uiBusy() || !idle || writeState !== 'ready';
  $('initial-config').hidden = true;
  $('initial-config').disabled = uiBusy() || !idle || writeState !== 'ready';
  $('read-saved').disabled = uiBusy() || !online || Boolean(localIdentity && !localAuthenticated);
  $('review-saved').disabled = uiBusy() || !online || writeState !== 'review';
  $('login-recovery').hidden = !radio;
  $('inspect-logins').disabled = uiBusy();
  $('retire-login').disabled = uiBusy() || !retirementDiscovery || !$('retirement-target').value;
  renderSetupResult();
  $('consumer-network-settings').disabled = uiBusy() || !idle || !localAuthenticated || Boolean(consumerAttempt);
  $('consumer-station-settings').disabled = $('consumer-network-settings').disabled;
  $('consumer-check-save').disabled = uiBusy() || !localAuthenticated || !consumerAttempt;
  $('pico-password-settings').disabled = uiBusy() || !idle || !localAuthenticated || !picoPasswordState || Boolean(consumerAttempt);
  $('pico-password-default').disabled = $('pico-password-settings').disabled || picoPasswordState?.data.wifi_default !== false || !currentConfig?.wifi?.ssid && !$('consumer-ssid').value;
  $('hostname-settings').disabled = uiBusy() || !idle || !hostnameState?.writable;
  $('hostname-save').disabled = uiBusy() || !idle || !hostnameState?.writable || hostnameUncertain;
  $('hostname-default').disabled = $('hostname-save').disabled;
  $('hostname-review').hidden = !hostnameReviewReady;
  $('hostname-review').disabled = uiBusy() || !idle;
  renderHostnameLink();
  $('restart').disabled = uiBusy() || !idle || snapshot?.job.state==='loaded' || !capabilities?.features?.restart || restartSent || Boolean(operationsSnapshot&&!operationsSnapshot.reset_allowed) || !consoleObservedMs || Date.now()-consoleObservedMs>15000;
  if ($('native-stop')) {
    const supported = WsprryControl.supported('schedule_stop',capabilities?.schedule_stop);
    $('native-stop').disabled = !connected || !unlocked || uiBusy() || nativeStopUnknown || !supported || !operationsTarget || !consoleObservedMs || Date.now()-consoleObservedMs>15000;
    if ($('wspr-enabled')) {
      const enabled=snapshot?.standalone?.enabled;
      $('wspr-enabled').checked=enabled===true && !disablePending;
      $('wspr-enabled').disabled=$('native-stop').disabled || disablePending || typeof enabled!=='boolean' ||
        (!enabled && (!idle || !currentConfig || currentConfig.enabled!==false || writeState!=='ready' || !!messageScheduleReadback?.data.saved?.enabled));
    }
    $('native-stop-read').hidden = !nativeStopUnknown && !disablePending;
    $('native-stop-read').disabled = !connected || !unlocked || uiBusy() || !supported || !operationsTarget;
  }
  if (hostnameState?.pending_restart) {
    $('consumer-network-settings').disabled = true;
    $('consumer-station-settings').disabled = true;
  }
  syncRfEngine();
  si5351Editor?.enable(controlsUnlocked() && !uiBusy() && idle && writeState==='ready');
  gpsEditor?.enable(controlsUnlocked() && !uiBusy() && idle && writeState==='ready' && WsprryControl.supported('gps',capabilities?.gps));
  if($('save-pins')) $('save-pins').disabled = uiBusy() || !idle || writeState !== 'ready' || !currentConfig;
  $('save-beacon-policy').disabled = $('save-pins').disabled || !WsprryControl.supported('gps',capabilities?.gps);
  $('message-settings').disabled = uiBusy() || !idle || snapshot.standalone.reboot_required || !messageSchedulingSupported();
  $('message-availability').textContent = !unlocked ? '' : !online ? (radio && !localAuthenticated ? 'Use the lock beside the hostname to unlock controls and prepare a message.' : 'Connection unavailable. Refresh status before preparing a message; RF output is unknown.') :
    uiBusy() ? 'Waiting for the current request to finish.' : !idle ? 'The transmitter is occupied or its job/output state does not permit a new job. Check Transmitter status above.' :
    snapshot.standalone.reboot_required ? 'Saved changes require a restart. Use Reset Pico in Transmitter status before preparing another job.' :
    !messageSchedulingSupported() ? 'Native message scheduling is unavailable on this device.' :
    'Prepare and explicitly save a message schedule. The Pico owns its recurring transmissions and validates timing and frequency.';
  if (savedProgress) {
    $('initial-config').disabled = uiBusy() || !idle || writeState !== 'ready' || !savedProgress.data.complete;
    $('apply-progress').disabled = uiBusy() || !idle || writeState !== 'ready' || !currentConfig || !['schedules','expires_utc_s'].some(key=>Object.hasOwn(savedProgress.data.fields,key));
    for (const domain of ['station','network']) $('apply-engineering-' + domain + '-progress').disabled = uiBusy() || !idle || writeState !== 'ready' || savedProgress.data.draft_revision === '0' || !savedProgress.data.apply_domains[domain];
    $('apply-station-progress').disabled = uiBusy() || !idle || writeState !== 'ready' || savedProgress.data.draft_revision === '0' || !savedProgress.data.station_complete || !savedProgress.data.wspr_plan?.supported || Boolean(consumerAttempt);
    $('consumer-station-settings').disabled ||= writeState !== 'ready';
  }

  if ($('schedule-save-help')) $('schedule-save-help').textContent = !unlocked ? '' : !online ? 'Sign in and refresh status before changing schedules.' :
    uiBusy() ? 'Waiting for the current request to finish.' : !idle ? 'Wait for inactive output and released control before saving schedules.' :
    writeState === 'readback' ? 'Before another save, choose Review saved settings. Your schedule edits are preserved.' :
    writeState === 'review' ? 'Review the comparison, then choose I reviewed these settings; enable saving. Your schedule edits are preserved.' :
    'Save WSPR configuration stores your edits as a draft. Apply WSPR configuration makes the saved schedule active. Use Transmit Enabled separately to permit transmission.';
  for (const id of passwordFields) setPasswordVisible(id,$(id).type === 'text');
  renderAccess(); renderSettingsRecovery();
  lockedFeedback?.update();
}
const initialStation = {callsign:'N0CALL',locator:'ZZ99',power_dbm:0};
function stationEntry(data,key) {
  // Explicitly cleared draft fields stay blank. Only absent initial fields
  // receive a visible placeholder; these are never applied configurations.
  return data.station[key] ?? (Object.hasOwn(data.fields,key) || data.applied_station ? '' : initialStation[key]);
}
function fill(c, network = c?.wifi) {
  currentConfig = c; dirty = false;
  defaultMessageDraft();
  const form = $('config').elements;
  if (!engineeringStationDirty) for (const name of ['callsign','locator','power_dbm']) form[name].value = c?.station[name] ?? initialStation[name];
  if (!engineeringNetworkDirty) {
    form.ssid.value = network?.ssid ?? '';
    form.ntp_ipv4.value = network?.ntp_ipv4 ?? 'pool.ntp.org';
  }
  if (radio) {
    for (const name of ['callsign','locator','power_dbm','ssid','password','ntp_ipv4']) form[name].readOnly = true;
    if (!consumerSetupDirty) {
      $('consumer-ssid').value = network?.ssid ?? '';
      $('consumer-time-server').value = network?.ntp_ipv4 ?? 'pool.ntp.org';
      $('consumer-callsign').value = c?.station.callsign ?? initialStation.callsign;
      $('consumer-locator').value = c?.station.locator ?? initialStation.locator;
      $('consumer-power').value = c?.station.power_dbm ?? 0;
    }
  }
  if (!engineeringNetworkDirty) clearPassword('config-password');
  form.schedules.value = (c?.schedules || [{period_s:600,phase_s:0}]).map(s => `${s.period_s} / ${s.phase_s}`).join('\n');
  si5351Editor?.load(c?.si5351 ?? null,c?.pins?.i2c_pair);
  gpsEditor?.load(c?.gps ?? null);
  fillPins(c?.pins);
  form.expiry.value = c?.expires_utc_s ? new Date(c.expires_utc_s * 1000).toISOString().slice(0,19) : '';
  utcEditors.forEach(editor=>editor.sync());
}
async function refresh(loadConfig = false, quiet = false) {
  const epoch=++observationEpoch;
  if(localIdentity && !radio && (!localAuthenticated || localLocked)) { controls(false); return; }
  if (radio) {
    try {
      const identity=await radio.identity();
      if (!radio.authenticated) {
        localAuthenticated=false;
        $('local-login').hidden=false; $('local-logout').hidden=true;
      }
      if(localIdentity && identity.device_id!==localIdentity.device_id) throw new Error('This is a different Pico.');
      if(localIdentity?.boot_id!==identity.boot_id || localIdentity?.generation!==identity.generation) {
        capabilities=null; capabilitiesBoot=null; operationsTarget=null; settingsLoadedBoot=null;
        localIdentity=identity; pageIdentity.bind(identity); loadConfig=true;
      } else localIdentity=identity;
    } catch(error) { clearConsole(error.message); controls(false); notice(error.message,true); return; }
    if(!settingsLoadedBoot) loadConfig=true;
  }
  ++publicStatusEpoch;
  if (loadConfig) requireReadback(false);
  const identityRequest = pageIdentity.request();
  // Keep this browser sequential so the other admitted client can progress.
  try {
    if (!capabilities) capabilities = (await api('capabilities')).data;
    if (!pinChoices) { try { pinChoices = (await api('pins')).data.choices; } catch (_) {} }
    const enhanced=globalThis.WsprryOperations?.supported(capabilities.operations_status);
    if(capabilities.operations_status!==undefined&&!enhanced) throw new Error('Unsupported operations status schema');
    const observation=(await api(enhanced?'operations':'status')).data;
    if(epoch!==observationEpoch) return;
    const boundBoot=localIdentity?.boot_id||operationsTarget?.boot_id||capabilitiesBoot;
    if(!radio&&!localIdentity&&boundBoot&&observation.job?.boot_id!==boundBoot) {
      const device=operationsTarget?.device_id||hostnameState?.target.device_id;
      snapshot=null; clearConsole('A different boot was observed. Checking the authenticated device identity.'); controls(false);
      const identity=(await api('hostname')).data;
      if(epoch!==observationEpoch) return;
      if(!device||identity.schema!=='hostname'||identity.target?.scope!=='member'||
         identity.target.device_id!==device||identity.target.boot_id!==observation.job?.boot_id||
         !/^[0-9a-f]{32}$/.test(identity.target.boot_id)||canonicalHostname(identity.active)!==identity.active)
        throw new Error('The new boot could not be bound to the same authenticated Pico');
      operationsTarget={...identity.target};requireReadback();
    }
    if(enhanced) {
      const expected=localIdentity?.boot_id?localIdentity:operationsTarget;
      if(!WsprryOperations.valid(observation,expected)) throw new Error('Operations observation is malformed or belongs to a different Pico or boot');
      operationsTarget={...observation.target}; operationsSnapshot=observation;
    } else {
      if(!WsprryOperations.basicValid(observation,localIdentity?.boot_id||operationsTarget?.boot_id||capabilitiesBoot)) throw new Error('Basic status is malformed or belongs to a different boot');
      operationsSnapshot=null;
      for(const field of ['mode','frequency','message','progress','correction']) consolePut('console-'+field,'Unavailable');
      consolePut('console-progress','Unknown');
      consolePut('console-frequency-label','Frequency');
      consolePut('console-next',''); $('console-next-item').hidden=true;
    }
    privateStatusVisible=true; snapshot=observation; consoleObservedMs=Date.now(); observedClockMs = Date.now();
    if(!enhanced) {
      const j=snapshot.job;
      consoleState(j.state==='failed'||j.output_active&&!['armed','running'].includes(j.state)?'Recovery required':'Job '+j.state, (j.output_active && !['armed','running'].includes(j.state)?'RF is reported active outside an accepted running job. ':j.state==='running'?'The accepted job is still running; RF may be off during keyed gaps. ':'')+'This connection supplies basic status. Contextual message, schedule and frequency details are unavailable. RF-off alone does not establish job completion.');
    }
    observedAt = new Date(observedClockMs).toISOString().slice(11,19) + ' UTC';
    if (capabilitiesBoot && capabilitiesBoot !== snapshot.job.boot_id) capabilities = (await api('capabilities')).data;
    if (capabilitiesBoot && capabilitiesBoot !== snapshot.job.boot_id) { driveEditor?.invalidate(); timingEditor?.invalidate(); filterEditor?.invalidate(); filterSaved=null; calibrationEditor?.invalidate(); frequencyEditor?.invalidate(); ntpTimeoutEditor?.invalidate(); grayLineEditor?.invalidate(); }
    capabilitiesBoot = snapshot.job.boot_id;
    const s = snapshot.standalone, n = snapshot.network;
    $('state').textContent = snapshot.job.state;
    $('job-result').textContent = snapshot.job.job_id ? `Job ${snapshot.job.job_id}: ${snapshot.job.state} · observed ${observedAt}` : 'No loaded job · observed ' + observedAt;
    if (s.last_job === snapshot.job.job_id && Number.isInteger(s.wspr_frame) && s.wspr_frame > 0 && s.wspr_frame <= s.wspr_frames && [1,2].includes(s.wspr_frames)) $('job-result').textContent += ` · standalone WSPR frame ${s.wspr_frame} of ${s.wspr_frames}${s.wspr_pair_pending ? ' · pair in progress' : ''}`;
    $('output').textContent = nativeStopUnknown ? 'Unknown · stop unconfirmed' : snapshot.job.output_active === true ? 'Active' : snapshot.job.output_active === false ? 'Inactive' : 'Unknown';
    $('clock').textContent = `${s.clock_state === 'holdover' ? 'Holdover' : s.clock_state === 'synchronized' ? 'Synchronized' : 'Unsynchronized'} · ±${(Number(s.uncertainty_ns)/1e6).toFixed(2)} ms`;
    $('owner').textContent = nativeStopUnknown ? 'Unknown · stop unconfirmed' : snapshot.job.owner_id === session ? 'This browser' : snapshot.job.owner_id === 'e'.repeat(32) ? 'Pico schedule' : snapshot.job.owner_id ? 'Other controller' : 'Available';
    $('network').textContent = `${n.link_status === 3 ? 'Connected' : 'Disconnected'} · ${n.ipv4 || 'No address'}`;
    await readHostname(identityRequest);
    await updateFieldTime(loadConfig);
    if(epoch!==observationEpoch) return;
    $('discovery-help').textContent = n.mdns_state === 'conflict' ? 'Another device is using this hostname. Resolve the duplicate, then retry with USB Console WIFI OFF and WIFI ON while idle. The device will not rename itself.' : n.mdns_reason === 'device_identity_mismatch' ? 'Credentials belong to a different device. Rebuild with this device’s certificate bundle and recover through USB Console.' : n.mdns_state === 'failed' ? 'Name discovery failed. Use the current IP address and check USB Console INFO.' : '';
    if (radio) {
      updateSetupReceipt();
    }
    $('recovery').textContent = !capabilities.active_execution_connections ? 'Network access may pause during native execution. Use USB Console STOP if remote stop is unavailable. ' : '';
    $('recovery').textContent += !s.storage_healthy ? 'Storage fault. Recover through USB Console.' : s.reboot_required ? 'Settings saved. Use Reset Pico to apply them.' : s.suspended ? 'Standalone operation is suspended.' : '';
    if (s.frequency_required) $('recovery').textContent += ' Future WSPR needs a saved dial before schedules can be enabled.';
    if (loadConfig) {
      const c = await api('config'); const config=checkedConfig(c);
      let network = config?.wifi;
      if (radio && !config) {
        const saved = (await api('consumer/setup/api/owner/v1/public-status')).data;
        if (saved.version !== 1 || saved.device_id !== localIdentity.device_id ||
            saved.boot_id !== localIdentity.boot_id || saved.generation !== localIdentity.generation ||
            ![4,5].includes(saved.profile_source) ||
            saved.network !== null && (typeof saved.network?.ssid !== 'string' || typeof saved.network?.time_server !== 'string'))
          throw new Error('Saved Wi-Fi could not be confirmed. Read the Pico identity and try again.');
        network = saved.network ? {ssid:saved.network.ssid,ntp_ipv4:saved.network.time_server} : undefined;
      }
      const preserveDraft=(dirty || engineeringStationDirty || engineeringNetworkDirty || consumerSetupDirty || progressEdits.size>0 || Boolean(saveAttempt));
      revision = c.revision;
      if(preserveDraft) currentConfig=config; else fill(config,network);
      const p = await readProgress(!preserveDraft); if (p && p.revision !== c.revision) throw new Error('Saved progress changed during reload');
      writeState = accessAuthenticated() && !settingsRecoveryNeeded ? 'ready' : 'readback';
      if(accessAuthenticated() && !settingsRecoveryNeeded) saveAttempt = null;
      if (!settingsRecoveryNeeded) $('save-reconcile-status').textContent = '';
      showProgress();
      if (radio) await readPicoPassword();
    }
    if (messageSchedulingSupported()) await readMessageSchedule();
    if(loadConfig) await loadAllSettings();
    if(epoch!==observationEpoch) return;
    renderConsole();
    messagePreview();
    if(!quiet) notice(''); controls(true);
  } catch (e) { if(epoch!==observationEpoch) return; clearConsole('Status could not be confirmed. RF output and current job state are unknown.'); if(radio&&!radio.authenticated) clearPrivateStatus(); markTitleStale(); snapshot = null; $('job-progress').textContent = 'Progress unavailable · status unknown'; $('state').textContent = 'Unknown · read failed'; $('output').textContent = 'Unknown'; for (const id of ['clock','owner','network']) $(id).textContent = 'Unknown'; $('discovery-help').textContent = ''; if (radio && !radio.authenticated) { localAuthenticated=false; $('local-login').hidden=false; $('local-logout').hidden=true; $('local-status').textContent='Controls locked. Public readback is unavailable.'; notice('Read-only status or settings could not be read: '+e.message+'. Check the connection and refresh. Your drafts are preserved.',true); } else notice('Connection unavailable: ' + e.message + '. The connection limit may be reached. Check Wi-Fi and the client certificate, then refresh.', true); controls(false); }
}
async function action(fn, options = {}) {
  if (accessClosing) return;
  let recoveryControl=null;
  return submissions.run(async token => {
    busy = true;
    try {
      controls(online);
      if(!accessClosing && true) await fn();
    } catch (e) {
      if(e.control) recoveryControl=e.control;
      if (!accessClosing && (e.serverResponse || e.unconfirmed) && (!radio || radio.authenticated)) await refresh();
      if (['revision_conflict','precondition_failed'].includes(e.code)) requireReadback();
      if (radio && !radio.authenticated) { localAuthenticated = false; $('local-login').hidden = false; $('local-logout').hidden = true; requireReadback(Boolean(saveAttempt)); }
      notice(e.message + (e.code ? ' (' + e.code + ')' : '') + (e.unconfirmed ? '. Outcome unconfirmed; no action was repeated.' : ''),true);
      if($('local-access').open) $('local-status').textContent=e.message;
      else $('local-status').textContent = localAuthenticated ? 'Authenticated. Request rejected; your edits are preserved.' : 'Connection or session unconfirmed. Inspect occupied logins if login cannot proceed; no action was repeated.';
    }
    finally {
      // Consumer requests are sequential. Keep other actions locked until this
      // readiness read completes, including after login or station application.
      try { if(!accessClosing && options.refreshFrequency!==false && (!options.background || submissions.token===token)) {
        frequencyRefreshing = true; controls(online);
        try { await frequencyEditor?.refresh(); }
        finally { frequencyRefreshing = false; }
      } } catch(error) { requireReadback(); notice('Readiness could not be confirmed. Read saved settings before another save. '+error.message,true); }
      finally { busy=false; controls(online); }
    }
  },{...options,drain:()=>{++observationEpoch;},message:options.message || 'Processing your Pico request.'}).finally(async () => {
    controls(online);
    if(recoveryControl && !accessClosing) {recoveryControl.reportValidity?.();recoveryControl.focus?.();}
    if(accessClosing) await finishLock();
  });
}
async function editorAction(name,fn) {
  if(uiBusy() || accessClosing) { if(uiBusy()) notice('Wait for the current Pico request to finish. No additional action was sent.',true); return; }
  activeEditor=name;
  try { return await action(fn,{message:'Reading or saving '+name.replaceAll('-',' ')+' settings.'}); }
  finally { activeEditor=null; controls(online); }
}
async function frequencyAction(fn) {
  return action(async () => {
    frequencyRefreshing = true;
    try { await fn(); } finally { frequencyRefreshing = false; }
  },{message:'Reading or saving the WSPR frequency.',refreshFrequency:false});
}
async function readPicoPassword() {
  try {
    const result = await api('consumer/password');
    if (result.data.schema !== 'pico-password' || !result.revision ||
        result.data.target?.device_id !== localIdentity.device_id ||
        result.data.target?.boot_id !== localIdentity.boot_id ||
        typeof result.data.wifi_default !== 'boolean' || result.data.saved !== true)
      throw new Error('The Pico password setting could not be confirmed. Refresh before changing it.');
    picoPasswordState = result;
    $('pico-password-form').hidden = false;
    $('pico-password-status').textContent = result.data.wifi_default
      ? 'Using the default: the Wi-Fi password saved on this Pico.'
      : 'Using a separate Pico password. Changing Wi-Fi does not change it.';
  } catch (error) {
    picoPasswordState = null;
    $('pico-password-form').hidden = error.code === 'not_found';
    if (error.code !== 'not_found') throw error;
  }
}
function picoPasswordSignedOut(message, uncertain = false) {
  ++observationEpoch; ++publicStatusEpoch; clearPrivateStatus();
  radio.clear(); picoPasswordState = null; localAuthenticated = false;
  $('local-login').hidden = false; $('local-logout').hidden = true;
  snapshot = null; requireReadback(uncertain || Boolean(saveAttempt)); controls(false); markTitleStale();
  $('pico-password-status').textContent = message;
  $('local-status').textContent = message;
  submissions.focus($('access-toggle'));
}
async function savePicoPassword(password) {
  if (!picoPasswordState) throw new Error('Read the Pico password setting before changing it.');
  try {
    const result = await api('consumer/password','PUT',{
      schema:'pico-password',target:picoPasswordState.data.target,password
    },picoPasswordState.revision);
    if (result.data.schema !== 'pico-password' || result.data.saved !== true ||
        result.data.wifi_default !== (password === null) ||
        result.data.target?.device_id !== localIdentity.device_id ||
        result.data.target?.boot_id !== localIdentity.boot_id)
      throw Object.assign(new Error('The Pico password save could not be confirmed.'),{unconfirmed:true});
    const message = password === null ? 'Pico password saved. Sign in with the saved Wi-Fi password.'
      : 'Pico password saved. Sign in with your new Pico password.';
    picoPasswordSignedOut(message); notice(message);
  } catch (error) {
    if (error.unconfirmed || error.code === 'password_save_unconfirmed') {
      picoPasswordSignedOut('Password change unconfirmed. Try signing in with the new password, then the previous password if refused. If neither works, restart the Pico and try again. Do not repeat the save automatically.',true);
      error.message = $('local-status').textContent;
    }
    throw error;
  } finally {
    clearPassword('pico-new-password'); clearPassword('pico-confirm-password');
  }
}
$('pico-password-form').onsubmit = event => {
  event.preventDefault();
  const password = $('pico-new-password').value, confirm = $('pico-confirm-password').value;
  const valid = /^[\x20-\x7e]{8,63}$/.test(password);
  const message = !valid ? 'Use 8–63 characters without accented letters or emoji.'
    : password !== confirm ? 'The Pico passwords do not match. Enter the same password twice.' : '';
  $('pico-password-error').textContent = message;
  for (const id of ['pico-new-password','pico-confirm-password']) $(id).setAttribute('aria-invalid',String(Boolean(message)));
  if (message) { const field=$(!valid ? 'pico-new-password' : 'pico-confirm-password'); globalThis.WsprryPicoSections?.reveal(field); field.focus(); return; }
  return action(() => savePicoPassword(password));
};
for (const id of ['pico-new-password','pico-confirm-password']) $(id).oninput = () => {
  $('pico-password-error').textContent = '';
  for (const field of ['pico-new-password','pico-confirm-password']) $(field).setAttribute('aria-invalid','false');
};
$('pico-password-default').onclick = () => action(() => savePicoPassword(null));
$('refresh').onclick = () => action(async () => {
  if(['unknown','unavailable'].includes(accessCarrier)) {
    await discoverLocal(); accessDiscovered=true; renderAccess();
    if(['unknown','unavailable'].includes(accessCarrier)) return;
  }
  await refresh();
});
$('local-login').onsubmit = event => {
  event.preventDefault();
  if(uiBusy() || accessClosing || accessLoginPending || !radio && !localIdentity) { clearPassword('local-password'); return; }
  const epoch=++accessEpoch, intended=localIdentity ? {...localIdentity} : null;
  accessLoginPending=true;
  return action(async () => {
    cancelReconnect();
    const password=$('local-password').value;
    clearPassword('local-password');
    $('local-status').textContent='Checking this login…';
    let succeeded=false;
    try {
      const identity=radio ? await radio.identity() : await (async()=>{
        const response=await fetch('/local/v1/identity',{cache:'no-store',credentials:'omit',redirect:'error',signal:AbortSignal.timeout(5000)});
        if(!response.ok) throw new Error('Read the local device identity before signing in.');
        return response.json();
      })();
      if(epoch!==accessEpoch) return;
      if(intended && (intended.device_id!==identity.device_id || intended.boot_id!==identity.boot_id)) {
        localIdentity=identity; pageIdentity.bind(identity);
        throw new Error('The Pico or its boot changed. Review its identity and unlock again explicitly.');
      }
      checkReturningDevice(identity.device_id);
      localIdentity=identity; pageIdentity.bind(identity); operationsTarget=null;
      if(radio) { await radio.login(password,identity); await radio.readPolicy(); }
      else await local('login','POST',{version:1,device_id:identity.device_id,password});
      succeeded=true;
      if(epoch!==accessEpoch) {
        // No newer login can start while this action owns the serialized client.
        try { if(radio) await radio.logout(); else await local('logout','POST',{}); }
        finally { radio?.clear(); }
        notice('Cancelled login ended. If logout was unconfirmed, inspect the occupied login before another attempt.');
        return;
      }
      localAuthenticated=true; localLocked=false;
      $('local-login').hidden=true; $('local-logout').hidden=false;
      $('local-status').textContent='Controls unlocked in this browser.';
      closeAccess(false);
      if(localIdentity.surface==='provisioned_preclock') await supplyPhoneTime();
      lastBrowserTimeRefresh = 0;
      await updateFieldTime(true);
      if(dirty || writeState!=='ready' && saveAttempt) { await refresh(); await readSavedKeepingDraft(); }
      else await refresh(true);
      if(radio && !picoPasswordState && localAuthenticated) await readPicoPassword();
    } finally {
      accessLoginPending=false; clearPassword('local-password');
      if(!succeeded || !localAuthenticated) { localAuthenticated=false; $('local-login').hidden=false; $('local-logout').hidden=true; }
      renderAccess();
    }
  },{message:'Checking the Pico password and unlocking controls.',cancel:closeAccess});
};
$('inspect-logins').onclick = () => action(async () => {
  retirementDiscovery = null;
  const discovery = await radio.recovery();
  const identity = await radio.identity();
  if (discovery.device_id !== identity.device_id || discovery.boot_id !== identity.boot_id || discovery.generation !== identity.generation) throw new Error('Pico changed during login inspection');
  retirementDiscovery = discovery;
  const lost = radio.lostSession;
  $('retirement-target').replaceChildren(new Option('Choose a login explicitly',''),...discovery.sessions.map(s =>
    new Option(`${s.selector} · ${s.state}${lost?.selector === s.selector && lost.boot_id === discovery.boot_id ? ' · retained selector from this tab' : ''}`,s.selector)));
  $('retirement-status').textContent = `Pico ${discovery.device_id}; ${discovery.interface} at ${discovery.authority}. A login may belong to another operator. Retirement ends only that login and cancels its undelivered effects. Saved settings and radio jobs remain. Enter the current Pico password below, select a login, then retire it.`;
});
$('retirement-target').onchange = () => controls(online);
$('retire-login').onclick = () => action(async () => {
  const target = $('retirement-target').value;
  if (!retirementDiscovery || !target) throw new Error('Inspect and select an occupied login first');
  if (!confirm(`Retire login ${target} on Pico ${retirementDiscovery.device_id}? It may belong to another operator. Its unsent reply effects will be cancelled; saved settings and radio jobs remain.`)) return;
  try {
    $('retirement-status').textContent = 'Authenticating retirement…';
    const result = await radio.retire($('retirement-password').value,retirementDiscovery,target);
    $('retirement-status').textContent = result.present ? 'Selected login retired. Log in explicitly, then read saved settings. No save was repeated.' : 'Selected login is already absent. Log in explicitly and read saved settings. No replacement session was created.';
    if (!radio.authenticated) { localAuthenticated=false; $('local-login').hidden=false; $('local-logout').hidden=true; }
    requireReadback();
  } catch (e) { $('retirement-status').textContent = 'Retirement result unconfirmed or rejected. Keep this exact selection for a new explicit authenticated retirement; it cannot affect a later occupant. ' + e.message; throw e; }
  finally {clearPassword('retirement-password');}
});
$('read-saved').onclick = () => action(readSavedKeepingDraft);
$('review-saved').onclick = () => action(async () => {
  if (writeState !== 'review' || !savedReadback) return;
  const current = await readApplication();
  if (JSON.stringify(current.data.target) !== JSON.stringify(savedReadback.target) || current.revision !== savedReadback.revision) {requireReadback();throw new Error('The Pico or its saved settings changed. Review saved settings again.');}
  revision = savedReadback.revision; currentConfig = savedReadback.config; writeState='ready';
  saveAttempt = null; settingsRecoveryNeeded = settingsReviewRequested = false;
  $('save-reconcile-status').textContent = '';
  renderSettingsRecovery();
  submissions.focus($('device-name'));
});
$('local-logout').onclick = lockAccess;
$('consumer-power').replaceChildren(new Option('Choose reported power',''),...[0,3,7,10,13,17,20,23,27,30,33,37,40,43,47,50,53,57,60]
  .map(power => new Option(String(power),String(power))));
for (const id of ['consumer-network-form','consumer-station-form']) $(id).oninput = event => { consumerSetupDirty = true; if (id === 'consumer-station-form') editedProgress(event); else consumerNetworkDirty = true; showDraftComparison(); };
async function saveConsumer(kind, savedStation) {
  setPasswordVisible('consumer-password',false);
  if (consumerAttempt) throw new Error('Check the previous saved result first');
  setupResultKind = kind; renderSetupResult();
  const status = $('consumer-save-status');
  status.textContent = 'Preparing your settings…';
  const epoch=accessEpoch;
  try {
    const identity = await radio.identity();
    if (identity.device_id !== localIdentity?.device_id || identity.boot_id !== localIdentity?.boot_id)
      throw new Error('The Pico or its boot changed. Read saved settings before another save.');
    localIdentity = identity;
    if (kind === 'station') {
      await readApplication();
      await reviewWspr(savedStation ? {callsign:savedStation.callsign,locator:savedStation.locator,power_dbm:savedStation.power_dbm} : {callsign:$('consumer-callsign').value.trim().toUpperCase(),
        locator:$('consumer-locator').value.trim().toUpperCase(),power_dbm:Number($('consumer-power').value)});
    }
    const prepared = kind === 'network' ? await radio.prepareNetwork(localIdentity, {
      ssid:$('consumer-ssid').value,password:$('consumer-password').value,time_server:$('consumer-time-server').value.trim()
    }) : await radio.prepareStation(localIdentity, {
      ...(savedStation ? {callsign:savedStation.callsign,locator:savedStation.locator,powerDbm:savedStation.power_dbm,progressRevision:savedProgress.revision} : {callsign:$('consumer-callsign').value.trim().toUpperCase(),locator:$('consumer-locator').value.trim().toUpperCase(),powerDbm:Number($('consumer-power').value)})
    });
    if(accessClosing || epoch!==accessEpoch) { prepared.submit=null; throw new Error('Controls locked before settings submission. Your draft is preserved; no save was submitted.'); }
    consumerAttempt=prepared;
    updateSetupReceipt();
    globalThis.WsprryPicoSections?.setup();
    await radio.submitSetup(consumerAttempt);
    status.textContent = 'Settings accepted. The Pico may reconnect and restart. Keep this tab open or use the continuation link after joining the saved network. Log in, then select Check saved result.';
  } catch (error) {
    status.textContent = consumerAttempt ? 'The save result is unconfirmed. Keep this tab open or use the continuation link. Log in when the Pico returns and select Check saved result before sending another save.' : error.message;
    throw error;
  } finally { clearPassword('consumer-password'); }
}
$('consumer-network-form').onsubmit = event => { event.preventDefault(); return action(() => saveConsumer('network')); };
$('consumer-station-form').onsubmit = event => { event.preventDefault(); return action(() => supportsProgress() ? saveProgressFields(stationProgressEdits(),true) : saveConsumer('station')); };
$('consumer-check-save').onclick = () => action(async () => {
  const result = await radio.checkSetup(consumerAttempt);
  $('consumer-save-status').textContent = result === 'saved' ? 'Your settings were saved and verified.' :
    result === 'failed' ? 'These settings were not saved. You can correct them and try again.' :
    'The result is still unconfirmed. Wait for the Pico to return, log in and check again. No save has been repeated.';
  if (result !== 'unconfirmed') { consumerAttempt = null; updateSetupReceipt(); await refresh(); await readSavedKeepingDraft(true,false); }
});
if (consumerAttempt) $('consumer-save-status').textContent = 'A save needs confirmation. Unlock controls, then select Check saved result. No save has been repeated.';
$('config').oninput = event => { dirty = true; editedProgress(event); showDraftComparison(); };
$('config').onsubmit = event => { event.preventDefault(); setPasswordVisible('config-password',false); return action(async () => {
  if (supportsProgress()) return saveConfigProgress();
  const f = $('config').elements;
  const schedules = f.schedules.value.trim().split('\n').map(line => {
    if (!/^\s*\d+\s*\/\s*\d+\s*$/.test(line)) throw new Error('Use interval / offset in seconds for each schedule');
    const [period_s,phase_s] = line.split('/').map(Number); return {period_s,phase_s};
  });
  if (!currentConfig) throw new Error('Complete station commissioning before saving WSPR configuration');
  const intended = {schedules,expires_utc_s:f.expiry.value ? utcFieldMs(f.expiry) / 1000 : 0};
  const patch = Object.fromEntries(Object.entries(intended).filter(([key,value]) =>
    JSON.stringify(value) !== JSON.stringify(currentConfig[key] ?? (key === 'expires_utc_s' ? 0 : undefined))));
  if (!Object.keys(patch).length) { notice('WSPR configuration already matches saved settings.'); return; }
  const application = await readApplication();
  const result = await api('config/update','POST',{schema:'config-update',target:application.data.target,mode:'merge',config:patch},revision); const confirmed=checkedConfig(result,false); revision = result.revision; fill(confirmed);
  await refresh(); notice(result.data.reboot_required ? 'Settings saved. Use Reset Pico to apply network or pin changes.' : 'Settings saved and applied.');
}); };
async function applyProgressDomain(domain) {
  if(domain==='radio') return applyWsprProgress();
  if (!savedProgress || writeState !== 'ready') throw new Error('Read and review saved progress before applying.');
  const target = savedProgress.data.target;
  const result = await api('progress/apply','POST',{schema:'progress',target:savedProgress.data.target,application:{draft_revision:savedProgress.data.draft_revision,domain}},savedProgress.revision);
  currentConfig = checkedConfig(result,false); revision = result.revision;
  await refresh();
  const reconciled = await reconcileConfirmedSettings(result,target,'Saved settings applied and read back. New edits can be saved; check Transmitter status for standalone WSPR operation.');
  // First station Apply unlocks Basic and Solar on this same boot.
  if (reconciled && domain === 'station') await grayLineEditor?.read();
  if (reconciled && domain === 'radio') for (const unit of ['enabled','schedules','expires_utc_s','pins']) {
    const outcome = $('progress-error-settings-' + unit);
    if (outcome && !progressEdits.has(unit)) { outcome.textContent = 'Saved value applied.'; outcome.classList.toggle('error',false); }
  }
  notice(result.data.reboot_required ? 'Saved progress applied. Network or pin changes need an explicit restart.' : 'Saved progress applied. Check the selected operation’s current status before transmitting.');
  return reconciled;
}
$('apply-progress').onclick = () => action(() => applyProgressDomain('radio'));
for (const domain of ['station','network']) $('apply-engineering-' + domain + '-progress').onclick = () => action(() => applyProgressDomain(domain));
$('apply-station-progress').onclick = () => action(async () => {
  if (!savedProgress || writeState !== 'ready') throw new Error('Read and review saved station progress before applying.');
  if (currentConfig) {
    if (capabilities?.features?.station_live_apply !== true) throw new Error('This Pico has not advertised live station application. Your draft is preserved.');
    await readApplication(); // Keep current-contract refusal before any station write.
    const confirmed = await applyProgressDomain('station');
    const message = confirmed
      ? 'Station settings applied. Your login remains active; new transmissions use the applied station details.'
      : 'Read saved settings and review the station result before another change. Your draft is preserved.';
    $('progress-station-status').textContent = $('consumer-save-status').textContent = message;
    if (confirmed) for (const key of ['callsign','locator','power_dbm']) {
      const outcome = $('progress-error-station-' + key);
      if (outcome && !progressEdits.has(key)) { outcome.textContent = 'Saved value applied.'; outcome.classList.toggle('error',false); }
    }
  } else {
    await saveConsumer('station',savedProgress.data.station);
  }
});
function checkedNativeStop(result, target) {
  const value=result.data, names=['message_enabled','output_active','owned','schema','stopped','target','wspr_enabled'];
  if (!value || (Object.hasOwn(value,'disable_pending') && (value.disable_pending!==true || value.stopped)) ||
      Object.keys(value).filter(key=>key!=='disable_pending').sort().join(',')!==names.join(',') || value.schema!=='schedule-stop' ||
      !value.target || Object.keys(value.target).sort().join(',')!=='boot_id,device_id,scope' ||
      value.target.scope!=='member' || value.target.device_id!==target.device_id || value.target.boot_id!==target.boot_id ||
      !['message_enabled','output_active','owned','stopped','wspr_enabled'].every(key=>typeof value[key]==='boolean') ||
      value.stopped && (value.message_enabled || value.wspr_enabled || value.output_active || value.owned) ||
      typeof result.revision!=='string' || !/^"[^"\x00-\x20\x7f]{1,126}"$/.test(result.revision))
    throw Object.assign(new Error('Native schedule stop status could not be bound to this Pico. Read current status before another action.'),{unconfirmed:true});
  return result;
}
if ($('wspr-enabled')) $('wspr-enabled').onchange=()=>{
  if ($('wspr-enabled').disabled) return;
  if (!$('wspr-enabled').checked) return stopOrFinish(true);
  const target={...operationsTarget}, expected=revision;
  return action(async()=>{
    const before=checkedNativeStop(await api('schedules/stop'),target);
    if (!before.data.stopped || before.revision!==expected) {
      requireReadback();
      throw new Error('Read the current disabled settings before enabling WSPR.');
    }
    const result=await api('config/update','POST',{schema:'config-update',target:before.data.target,mode:'merge',config:{enabled:true}},expected);
    await reconcileConfirmedSettings(result,before.data.target,'WSPR permission saved. Check Transmitter Status for output.');
    await refresh();
  });
};
if ($('native-stop')) $('native-stop').onclick=()=>stopOrFinish(false);
function stopOrFinish(finish) {
  clearTimeout(cwDraftTimer);
  if ($('native-stop').disabled) return;
  grayLineEditor?.cancel?.();
  const target={...operationsTarget};
  return action(async()=>{
    try {
      const before=checkedNativeStop(await api('schedules/stop'),target);
      const stopped=checkedNativeStop(await api('schedules/stop','POST',{schema:'schedule-stop',target:before.data.target,stop:finish?'after_current':true},before.revision),target);
      disablePending=finish && stopped.data.disable_pending===true;
      if (disablePending) {
        requireReadback();
        $('native-stop-status').textContent='Finishing the current transmission. Future starts are blocked. Keep power on until you confirm the saved disable with Read stop status.';
        return;
      }
      if (!stopped.data.stopped) throw Object.assign(new Error('Native schedule stop is unconfirmed.'),{unconfirmed:true});
      nativeStopUnknown=false;requireReadback();
      $('native-stop-status').textContent='Native schedules are disabled and their output is confirmed inactive and unowned. Read saved settings before explicitly enabling a schedule again. Your entries are preserved.';
      await refresh();
    } catch(error) {
      nativeStopUnknown=true;
      $('native-stop-status').textContent='Stop was refused or its outcome is unconfirmed. Read stop status before another action. A lost connection does not confirm inactive output; use local USB Console recovery if the Pico cannot be reached.';
      throw error;
    }
  },{message:'Stopping native schedules.',refreshFrequency:false});
};
if ($('native-stop-read')) $('native-stop-read').onclick=()=>{
  if ($('native-stop-read').disabled) return;
  const target={...operationsTarget};
  return action(async()=>{
    const observed=checkedNativeStop(await api('schedules/stop'),target);
    nativeStopUnknown=false;requireReadback();
    disablePending=observed.data.disable_pending===true;
    $('native-stop-status').textContent=disablePending ? 'Disable is pending. Keep power on and read stop status again.' : observed.data.stopped
      ? 'Current native schedules are disabled and output is confirmed inactive and unowned. Your entries are preserved. Read saved settings before explicitly enabling again.'
      : 'Current native schedules or output are not confirmed stopped. Review transmitter status and explicitly stop again, or use local USB Console recovery.';
    await refresh();
  },{message:'Reading native schedule stop status.',refreshFrequency:false});
};
$('restart').onclick = () => action(async () => {
  if (restartSent) return;
  if($('restart').disabled && !busy) return;
  if (!snapshot || snapshot.job.owner_id!==null || snapshot.job.output_active!==false || !['empty','complete','aborted','missed'].includes(snapshot.job.state) || operationsSnapshot&&!operationsSnapshot.reset_allowed) throw new Error('Read current idle status before resetting the Pico');
  const context=snapshot, epoch=observationEpoch, stamp=consoleObservedMs;
  const current=()=>snapshot===context&&observationEpoch===epoch&&stamp&&Date.now()-stamp<=15000&&(!radio||radio.authenticated);
  if(!current()) throw new Error('Refresh current idle status before resetting the Pico');
  if (!confirm('Reset Pico? Saved settings are retained. Enabled schedules can resume after clock and safety checks; consumed occurrences are not replayed. This tab keeps your drafts. Sign in again to confirm the same Pico and a new boot.')) return;
  if(!current()) throw new Error('Status expired while confirming reset. Refresh, then choose Reset Pico again. No reset was sent.');
  const before = context.job.boot_id;
  if (!before) throw new Error('Refresh status before restarting');
  const named = await readHostname();
  const saved = await api('config');
  if(!current()) throw new Error('Status changed during reset readback. Refresh before a new Reset Pico action. No reset was sent.');
  if (named && saved.revision !== named.revision) throw new Error('Saved settings changed. Refresh and review the intended hostname before restarting.');
  const expected = {device: context.target?.device_id || context.job.device_id || localIdentity?.device_id || named?.target.device_id,
    boot: before, name: named?.saved || context.network.configured_hostname};
  if (!/^[0-9a-f]{32}$/.test(expected.device) || !canonicalHostname(expected.name))
    throw new Error('Read the confirmed device hostname before restarting.');
  returnReceipt = expected;
  showContinuation(expected);
  restartSent = true; // Sent once, including an unknown/lost acknowledgement.
  try { await api('restart', 'POST', {}, saved.revision); }
  catch (error) {
    if (error.serverResponse) { restartSent = false; throw error; }
    $('restart-status').textContent = 'Restart acknowledgement lost. Checking once; another restart will not be sent.';
  }
  ++observationEpoch; snapshot = null; clearConsole('Reset requested or acknowledgement lost. Waiting for the same Pico and a new authenticated boot.'); controls(false); markTitleStale();
  void monitorRestart(expected);
});
const morseAlphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/?.,-+=';
const morseCodes = ['.-','-...','-.-.','-..','.','..-.','--.','....','..','.---','-.-','.-..','--','-.','---','.--.','--.-','.-.','...','-','..-','...-','.--','-..-','-.--','--..','-----','.----','..---','...--','....-','.....','-....','--...','---..','----.','-..-.','..--..','.-.-.-','--..--','-....-','.-.-.','-...-'];
function nanoDecimal(text, label) {
  const value = String(text).trim();
  if (!/^\d+(\.\d{1,9})?$/.test(value)) throw new Error(label + ': use a positive number with at most nine decimal places');
  const [whole, fraction = ''] = value.split('.');
  const n = BigInt(whole)*1000000000n + BigInt(fraction.padEnd(9,'0'));
  if (n > 18446744073709551615n) throw new Error(label + ' is too large');
  return n;
}
function durationText(ns) {
  const negative = ns < 0n;
  const absolute = negative ? -ns : ns;
  const minutes = absolute / 60000000000n;
  const seconds = absolute / 1000000000n % 60n;
  const fraction = (absolute % 1000000000n).toString().padStart(9,'0').replace(/0+$/,'');
  return (negative ? '-' : '') + (minutes ? minutes + ' min ' : '') + seconds + (fraction ? '.' + fraction : '') + ' s';
}
function messageSchedulingSupported() {
  const d=capabilities?.message_schedule;
  return !!globalThis.WsprryMessageSchedule && WsprryControl.supported('message_schedule',d);
}
function messageSchedulingControls() {
  if (!$('message-scheduling')) return;
  const supported=messageSchedulingSupported(), recurring=true;
  const value=messageScheduleReadback?.data, needsRead=messageScheduleUncertain || !value;
  const recovery=value?.state==='recovery_required';
  $('message-scheduling').hidden=!supported;
  $('message-recurrence').hidden=!recurring;
  $('message-interval').disabled=!recurring;
  for (const button of $('message-recurrence').querySelectorAll?.('button')||[]) button.disabled=!recurring;
  $('message-schedule-controls').hidden=!supported || !(recurring || value?.saved || recovery || needsRead);
  $('message-submit').textContent='Apply CW settings';
  $('message-submit').disabled=recurring && (messageScheduleUncertain || !value?.writable || !!value.saved?.enabled || !!currentConfig?.enabled);
  const authorized=online && !nativeStopUnknown && !(localIdentity && !localAuthenticated) && !uiBusy();
  if ($('signal-select')) {
    const selected=value?.selection, mode=editorMode();
    const applied=mode==='wspr' ? selected?.wspr_applied : value?.profiles?.[mode];
    $('signal-select').disabled=!authorized || needsRead || recovery || !applied || selected?.mode===mode || value?.pause_pending || !!cwDraftWrite;
    $('signal-selection').textContent=needsRead || !selected ? 'Read saved settings to verify selection.' :
      selected.mode==='wspr' && !selected.wspr_applied ? 'Signal setup required.' : 'Selected: '+selected.mode.toUpperCase();
    $('cw-switch').hidden=!selected || selected.mode==='wspr';
    $('wspr-switch').hidden=!$('cw-switch').hidden;
  }
  if ($('cw-enabled')) {
    $('cw-enabled').checked=Boolean(value?.saved?.enabled && !value.pause_pending);
    $('cw-enabled').disabled=!authorized || needsRead || recovery || !value?.saved || value.pause_pending ||
      (!value.saved.enabled && (!value.writable || value.selection?.mode!==value.saved.message.mode));
  }
  $('message-schedule-read').hidden=!needsRead;
  $('message-schedule-read').disabled=!authorized;
  if ($('cw-restore')) $('cw-restore').hidden=!value?.drafts[$('message-mode').value] || needsRead;
  $('message-schedule-adopt').hidden=!value?.saved || needsRead;
  $('message-schedule-adopt').disabled=!authorized || !value?.saved || needsRead;
  $('message-schedule-pause').hidden=needsRead || value?.pause_pending || !recovery;
  $('message-schedule-pause').disabled=!authorized || needsRead || value?.pause_pending || !(value?.saved?.enabled || recovery);
  $('message-schedule-pause').textContent='Acknowledge interrupted schedule';
  $('message-schedule-help').hidden=needsRead || value?.pause_pending || recovery || !value?.saved?.enabled;
}
function describeMessageSchedule() {
  const value=messageScheduleReadback?.data;
  if (!value) return;
  const labels={not_configured:'No saved message schedule.',paused:'CW is disabled. Review the applied settings before turning on Transmit Enabled.',pausing:'Pause requested. The current transmission will finish before the pause is confirmed as saved. Keep the Pico powered until confirmation.',recovery_required:'Schedule needs review. Check transmitter status; once idle, choose Acknowledge interrupted schedule before saving a new enabled schedule.',waiting:'Message schedule enabled.',waiting_for_time:'Waiting for valid transmitter time.',waiting_for_transmitter:'Waiting for the transmitter to become available.',expired:'The schedule end has been reached.',restart_required:'A device restart is required before scheduling.',suspended:'Automatic transmissions are suspended.',armed:'Next scheduled transmission is armed.',running:'Scheduled message is running.',unavailable:'Saved schedule is unavailable.'};
  const next=value.next_start_utc_ns ? ' Next start: '+new Date(Number(BigInt(value.next_start_utc_ns)/1000000n)).toISOString().slice(0,19).replace('T',' ')+' UTC.' : '';
  $('message-schedule-status').textContent=(messageScheduleUncertain?'Previous action is unconfirmed. Read saved schedule explicitly before another save. ':'')+(labels[value.state]||WsprryMessageSchedule.blocked[value.state]||'Transmitter state: '+value.state+'.')+next+(value.last_error?' '+value.last_error.code+'.':'');
}
function checkedMessageSchedule(result) {
  if (!result.revision || result.data?.preparation_lead_ns!==capabilities.message_schedule.preparation_lead_ns || !WsprryMessageSchedule.valid(result.data,{device_id:localIdentity?.device_id,boot_id:snapshot?.job.boot_id})) throw new Error('Saved message schedule is unconfirmed. Your entries are preserved.');
  return result;
}
async function readMessageSchedule(explicit=false) {
  if (!messageSchedulingSupported()) return;
  try {
    const next=checkedMessageSchedule(await api('message-schedule'));
    // Queued actions pin this observation while a background read drains.
    // Preserve that reference only for the same revision and entire validated document.
    if (next.revision!==messageScheduleReadback?.revision ||
        JSON.stringify(next.data)!==JSON.stringify(messageScheduleReadback.data))
      messageScheduleReadback=next;
    if (explicit) {
      if (messageScheduleUncertain) {
        $('message-result').textContent='';
        $('message-result').classList.toggle('error',false);
      }
      messageScheduleUncertain=false;
    }
    describeMessageSchedule();messageSchedulingControls();
  } catch(error) {
    messageScheduleReadback=null;
    $('message-schedule-status').textContent='Saved message schedule unavailable. Your entries are preserved. '+error.message;
    messageSchedulingControls();
    throw error;
  }
}
let cwDraftTimer, cwDraftWrite;
function queueCwDraft() {
  clearTimeout(cwDraftTimer);
  const observed=messageScheduleReadback;
  if (!observed || messageScheduleUncertain || nativeStopUnknown || !observed.data.writable ||
      (observed.data.selection?.enabled && observed.data.selection.mode===$('message-mode').value)) return;
  const state=messageDraftState();
  cwDraftTimer=setTimeout(async()=>{
    if (state!==messageDraftState() || observed!==messageScheduleReadback || uiBusy() ||
        cwDraftWrite || nativeStopUnknown || !online || messageScheduleUncertain) return;
    let draft;
    try {
      const plan=messagePlan();
      const recurrence=cwRecurrence();
      if (plan.duration+BigInt(capabilities.message_schedule.preparation_lead_ns)>BigInt(recurrence.repeat_minutes)*60000000000n) return;
      draft={enabled:false,...recurrence,message:plan.body};
    } catch { return; }
    const mode=draft.message.mode;
    if (JSON.stringify(observed.data.drafts[mode])===JSON.stringify(draft)) return;
    const body={schema:'message-schedule',target:observed.data.target,draft};
    try {
      cwDraftWrite=api('message-schedule','PUT',body,observed.revision);
      const result=checkedMessageSchedule(await cwDraftWrite);
      if (observed!==messageScheduleReadback || nativeStopUnknown) return;
      if (!result.data.drafts[mode] || JSON.stringify(result.data.saved)!==JSON.stringify(observed.data.saved))
        throw Error();
      messageScheduleReadback=result;
      if (state===messageDraftState()) $('message-result').textContent='CW draft saved. Apply it before enabling transmission.';
      else queueCwDraft();
    } catch {
      if (observed===messageScheduleReadback) {
        messageScheduleUncertain=true;
        $('message-result').textContent='CW draft unconfirmed. Read the saved schedule to check for changes.';
        messageSchedulingControls();
      }
    } finally { cwDraftWrite=null; messageSchedulingControls(); }
  },800);
}
async function saveMessageSchedule() {
  clearTimeout(cwDraftTimer);
  if (cwDraftWrite) await cwDraftWrite;
  clearTimeout(cwDraftTimer);
  if (!messageSchedulingSupported()) throw new Error('This firmware does not support saved message schedules.');
  if (messageScheduleUncertain) throw new Error('Read the saved schedule before another save. Your entries are preserved.');
  if (!messageScheduleReadback) throw new Error('Read the saved schedule first.');
  const submittedDraft=messageDraftState();
  const plan=messagePlan();
  const {start_minute,start_second,repeat_minutes:minutes}=cwRecurrence();
  const lead=BigInt(capabilities.message_schedule.preparation_lead_ns);
  if (plan.duration+lead>BigInt(minutes)*60000000000n) throw new Error('The complete transmission and preparation time must fit the repeat interval. Increase the interval.');
  const body={schema:'message-schedule',target:messageScheduleReadback.data.target,schedule:{enabled:false,start_minute,start_second,repeat_minutes:minutes,message:plan.body}};
  try {
    messageScheduleReadback=checkedMessageSchedule(await api('message-schedule','PUT',body,messageScheduleReadback.revision));
    messageBaseline=submittedDraft;
    appliedMessage=JSON.stringify(messageScheduleReadback.data.saved);
    describeMessageSchedule();$('job-result').textContent='CW settings applied. Transmission remains disabled.';
  } catch(error) {
    messageScheduleUncertain=true;
    $('message-schedule-status').textContent='Schedule save is rejected or unconfirmed. Your entries are preserved. Read saved schedule before sending another save. '+error.message;
    throw error;
  } finally {messageSchedulingControls();}
}
if ($('cw-enabled')) $('cw-enabled').onchange=()=>{
  const observed=messageScheduleReadback;
  const enable=$('cw-enabled').checked;
  describeMessageSchedule();
  if (!observed?.data.saved || messageScheduleUncertain || nativeStopUnknown || $('cw-enabled').disabled) return;
  if (!enable) return $('message-schedule-pause').onclick();
  if (messageDraftState()!==messageBaseline || appliedMessage!==JSON.stringify(observed.data.saved)) {
    $('cw-enabled').checked=false;
    $('message-schedule-status').textContent='Review and apply your changes before enabling CW.';
    return;
  }
  return action(async()=>{
    if (observed!==messageScheduleReadback || nativeStopUnknown) return;
    const body={schema:'message-schedule',target:observed.data.target,schedule:{...observed.data.saved,enabled:true}};
    try {
      messageScheduleReadback=checkedMessageSchedule(await api('message-schedule','PUT',body,observed.revision));
      if (!messageScheduleReadback.data.saved?.enabled) throw new Error('CW enablement was not confirmed.');
      describeMessageSchedule();
    } catch(error) {
      messageScheduleUncertain=true;
      describeMessageSchedule();
      throw error;
    }
  });
};
if ($('message-schedule-read')) $('message-schedule-read').onclick=()=>action(()=>readMessageSchedule(true));
if ($('message-schedule-pause')) $('message-schedule-pause').onclick=()=>action(async()=>{
  if (!messageScheduleReadback || messageScheduleUncertain) throw new Error('Read saved schedule before pausing.');
  try {
    messageScheduleReadback=checkedMessageSchedule(await api('message-schedule/pause','POST',{schema:'message-schedule',target:messageScheduleReadback.data.target,pause:true},messageScheduleReadback.revision));
    describeMessageSchedule();
  } catch(error) {messageScheduleUncertain=true;$('message-schedule-status').textContent='Pause is rejected or unconfirmed. Read saved schedule before another action. '+error.message;throw error;}
});
function adoptMessageSchedule(prompt=true,s=messageScheduleReadback?.data.saved) {
  if (!s || prompt && !confirm('Replace the current message draft with the saved schedule?')) return;
  const m=s.message, decimal=n=>{const x=BigInt(n),f=(x%1000000000n).toString().padStart(9,'0').replace(/0+$/,'');return String(x/1000000000n)+(f?'.'+f:'');};
  const multipliers={};
  for (const [field,key] of [['dash','dash_ns'],['intra','intra_gap_ns'],['character','character_gap_ns'],['word','word_gap_ns']]) {
    const n=BigInt(m.timing[key])*1000000000n,d=BigInt(m.timing.dot_ns);
    if(n%d) {notice('Saved timing cannot be represented by this editor. Your draft is preserved.',true);return;}
    multipliers[field]=decimal(n/d);
  }
  $('message-text').value=m.message;$('message-mode').value=m.mode;displayedMessageMode=m.mode;
  const base=BigInt(m.mode==='fskcw'?m.space_frequency_nhz:m.frequency_nhz),top=BigInt(m.mode==='fskcw'?m.frequency_nhz:m.space_frequency_nhz);
  $('message-frequency').value=decimal(base);$('message-shift').value=m.mode==='qrss'?'5':decimal(top-base);
  $('message-dot').value=decimal(m.timing.dot_ns);$('message-repeats').value=m.repeat_count;$('message-gap').value=decimal(m.repeat_gap_ns);
  for (const [field,value] of Object.entries(multipliers)) $('message-'+field).value=value;
  $('message-minute').value=s.start_minute;
  $('message-second').value=s.start_second;
  $('message-interval').value=s.repeat_minutes;
  messageEdited=false;messageTextEdited=true;messagePreview();utcEditors.forEach(editor=>editor.sync());
  messageBaseline=messageDraftState();
  appliedMessage=JSON.stringify({...s,enabled:false});
  return true;
}
if ($('cw-restore')) $('cw-restore').onclick=()=>{
  const draft=messageScheduleReadback?.data.drafts[$('message-mode').value];
  if (!draft || !confirm('Replace the displayed settings with the saved CW draft?')) return;
  clearTimeout(cwDraftTimer);
  adoptMessageSchedule(false,draft);
  appliedMessage=null;
  $('message-result').textContent='Saved CW draft restored. Apply it before enabling transmission.';
};
if ($('message-schedule-adopt')) $('message-schedule-adopt').onclick=()=>adoptMessageSchedule();

function messageFrequencyFields() {
  const mode = $('message-mode').value;
  $('message-frequency-label').textContent = mode === 'fskcw' ? 'Space frequency (Hz)' : mode === 'dfcw' ? 'Dot frequency (Hz)' : 'Carrier frequency (Hz)';
  $('message-frequency-help').textContent = mode === 'fskcw' ? 'Direct RF space frequency. Mark is above space by the positive shift; gaps within a message use space. Repeat gaps have RF off.' : mode === 'dfcw' ? 'Direct RF dot frequency. Dash is above dot by the positive shift; both use the selected dot length. Gaps have RF off.' : 'Direct RF carrier frequency. Dots and dashes use this frequency; gaps have RF off.';
  $('message-shift').disabled = mode === 'qrss';
  $('message-shift-help').textContent = mode === 'qrss' ? 'Unused in QRSS. Your shift entry is kept for FSKCW and DFCW.' : mode === 'fskcw' ? 'Positive shift in Hz: mark = space + shift.' : 'Positive shift in Hz: dash = dot + shift.';
}
function messageFrequencies(mode) {
  const fail = (id, text) => { const error = new Error(text); error.input = id; throw error; };
  const parse = (id, label) => { try { return nanoDecimal($(id).value,label); } catch (error) { error.input=id; throw error; } };
  const base = parse('message-frequency',mode === 'fskcw' ? 'Space frequency' : mode === 'dfcw' ? 'Dot frequency' : 'Carrier frequency');
  if (!base) fail('message-frequency','Enter a frequency greater than zero.');
  const shift = mode === 'qrss' ? 0n : parse('message-shift','Frequency shift');
  if (mode !== 'qrss' && !shift) fail('message-shift','Enter a frequency shift greater than zero.');
  const upper = base + shift;
  if (upper > 18446744073709551615n) fail('message-shift','Frequency plus shift is too large. Reduce the frequency or shift.');
  const states = mode === 'qrss' ? [['Carrier',base]] : mode === 'fskcw' ? [['Space',base],['Mark',upper]] : [['Dot',base],['Dash',upper]];
  const ranges = capabilities?.execution?.frequency_ranges;
  for (const [name,frequency] of states) {
    if (Array.isArray(ranges) && !ranges.some(r => frequency >= BigInt(r.minimum_nhz) && frequency <= BigInt(r.maximum_nhz)))
      fail(frequency === base ? 'message-frequency' : 'message-shift',name + ' frequency is outside the available engine ranges. Choose a frequency and shift within those ranges.');
  }
  const hz = n => { const fraction=(n%1000000000n).toString().padStart(9,'0').replace(/0+$/,''); return n/1000000000n + (fraction ? '.'+fraction : '') + ' Hz'; };
  return {frequency:mode === 'fskcw' ? upper : base,second:mode === 'qrss' ? 0n : mode === 'fskcw' ? base : upper,preview:states.map(([name,n])=>name+' '+hz(n)).join(' · ')};
}
function messagePlan(timingOnly = false) {
  const text = $('message-text').value, mode = $('message-mode').value;
  if (/(^|[^A-Z0-9])N0CALL([^A-Z0-9]|$)/i.test(text)) throw new Error('Replace the N0CALL placeholder before transmitting.');
  if (!text || text.length > 32) throw new Error('Use 1–32 characters, including spaces. The message has ' + text.length);
  if (!['qrss','fskcw','dfcw'].includes(mode)) throw new Error('Choose QRSS, FSKCW or DFCW');
  const frequencies = timingOnly ? null : messageFrequencies(mode);
  const dot = nanoDecimal($('message-dot').value, 'Dot length');
  const scaled = (id, label) => {
    const product = dot * nanoDecimal($(id).value, label);
    if (product % 1000000000n) throw new Error(label + ' must produce a whole number of nanoseconds');
    return product / 1000000000n;
  };
  const timing = {dot_ns:dot,dash_ns:scaled('message-dash','Dash length'),intra_gap_ns:scaled('message-intra','Element gap'),character_gap_ns:scaled('message-character','Character gap'),word_gap_ns:scaled('message-word','Word gap')};
  if (Object.values(timing).some(n=>n<=0n || n>18446744073709551615n)) throw new Error('Dot, dash and gap lengths must be positive and within the device timing range');
  const repeat = Number($('message-repeats').value), repeatGap = nanoDecimal($('message-gap').value,'Repeat gap');
  if (!Number.isInteger(repeat) || repeat < 1 || repeat > 512 || (repeat > 1 && !repeatGap)) throw new Error('Use 1–512 repeats and a positive gap between repeats');
  let duration = 0n, events = 0;
  for (let i = 0; i < text.length; ++i) {
    if (/[ \t\r\n\f\v]/.test(text[i])) continue;
    if (text.charCodeAt(i) > 127) throw new Error('Unsupported character: ' + text[i]);
    const code = morseCodes[morseAlphabet.indexOf(text[i].toUpperCase())];
    if (!code) throw new Error('Unsupported character: ' + text[i] + '. Use the alphabet shown above');
    for (let n = 0; n < code.length; ++n) {
      duration += mode === 'dfcw' || code[n] === '.' ? dot : timing.dash_ns; ++events;
      if (n+1 < code.length) { duration += timing.intra_gap_ns; ++events; }
    }
    let next = i+1; while (next < text.length && /[ \t\r\n\f\v]/.test(text[next])) ++next;
    if (next < text.length) { duration += next === i+1 ? timing.character_gap_ns : timing.word_gap_ns; ++events; }
  }
  if (!events) throw new Error('Include at least one Morse character');
  duration = duration*BigInt(repeat) + repeatGap*BigInt(repeat-1) + 1000n;
  events = events*repeat + repeat;
  const maximum = capabilities?.execution?.max_job_duration_ns ? BigInt(capabilities.execution.max_job_duration_ns) : 3600000000000n;
  if (duration > maximum || duration > 3600000000000n) throw new Error('Calculated duration: ' + durationText(duration) + '. Maximum: ' + durationText(maximum < 3600000000000n ? maximum : 3600000000000n) + '. Shorten the timing or reduce repeats');
  if (events > (capabilities?.execution?.max_events || 512)) throw new Error(events + ' events exceed the device limit of ' + (capabilities?.execution?.max_events || 512) + '. Reduce repetition or use a simpler message');
  if (timingOnly) return {duration,events};
  return {duration,events,frequencies:frequencies.preview,body:{mode,message:text,frequency_nhz:frequencies.frequency.toString(),space_frequency_nhz:frequencies.second.toString(),timing:Object.fromEntries(Object.entries(timing).map(([k,v])=>[k,v.toString()])),repeat_count:repeat,repeat_gap_ns:repeatGap.toString(),allow_frequency_adjustment:true}};
}
let displayedMessageMode=$('message-mode').value;
let messageEdited = false;
let messageTextEdited = false;

function defaultMessageDraft() {
  const before = messageDraftState();
  const clean = before === messageBaseline;
  if (!messageTextEdited) $('message-text').value = '73 DE ' + (currentConfig?.station.callsign || 'N0CALL');
  if (clean) messageBaseline = messageDraftState();
}

// Compare editor values with the initial, loaded or confirmed-saved draft.
// Nonempty saved messages are readback, and clearing a field is still an edit.
function messageDraftState() {
  return JSON.stringify(['text','mode','frequency','shift','dot','repeats','gap','dash',
    'intra','character','word','minute','second','interval'].map(key=>$('message-'+key).value));
}
let messageBaseline=messageDraftState();
function hasUnsavedDraft() {
  return dirty || consumerSetupDirty || hostnameDraft || engineeringStationDirty ||
    engineeringNetworkDirty || messageDraftState()!==messageBaseline;
}
function cwRecurrence() {
  function whole(id,low,high,label) {
    const field=$('message-'+id), value=Number(field.value);
    const valid=/^[0-9]+$/.test(field.value) && Number.isSafeInteger(value) && value>=low && value<=high;
    field.setAttribute('aria-invalid',String(!valid));
    if (!valid) throw new Error(label+' must be a whole number from '+low+' to '+high+'.');
    return value;
  }
  return {start_minute:whole('minute',0,59,'Start Minute'),start_second:whole('second',0,59,'Start Second'),
    repeat_minutes:whole('interval',1,307445734,'Repeat Interval')};
}
function previewCwStart() {
  const field=$('message-next');
  try {
    const {start_minute,start_second,repeat_minutes}=cwRecurrence(), clock=snapshot?.standalone;
    if (!['synchronized','holdover'].includes(clock?.clock_state) || !clock.utc_now_ns)
      throw new Error('Waiting for Pico UTC time.');
    const hour=3600000000000n, period=BigInt(repeat_minutes)*60000000000n;
    const now=BigInt(clock.utc_now_ns), first=now+BigInt(capabilities.message_schedule.preparation_lead_ns);
    let next=now-now%hour+BigInt(start_minute*60+start_second)*1000000000n;
    if(next<first) next+=((first-next+period-1n)/period)*period;
    if(next>=4102444800000000000n) throw new Error('Next start exceeds the Pico clock range.');
    field.textContent='CW start preview · '+new Date(Number(next/1000000n)).toISOString().slice(0,19).replace('T',' ')+' UTC, subject to station readiness and Solar Scheduling.';
  } catch(error) {field.textContent=error.message;}
}
function messagePreview() {
  previewCwStart();
  messageFrequencyFields();
  messageSchedulingControls();
  if (!$('message-text').value) $('message-duration').textContent = 'Transmission length: not calculated.';
  else {
    try { $('message-duration').textContent = 'Transmission length: ' + durationText(messagePlan(true).duration) + ' · includes repeats and gaps.'; }
    catch (error) { $('message-duration').textContent = 'Transmission length unavailable: ' + error.message; }
  }
  for (const id of ['message-frequency','message-shift']) $(id).setAttribute('aria-invalid','false');
  if (!messageEdited && (!$('message-text').value || !$('message-frequency').value)) {
    $('message-preview').textContent = $('message-text').value ? 'Enter a carrier frequency and review the message before saving or transmitting.' : 'Enter a message and frequency to calculate its duration.';
    $('message-preview').classList.toggle('error',false); return;
  }
  try { const p = messagePlan(); $('message-preview').textContent = p.frequencies + ' · ' + durationText(p.duration) + ' · ' + p.events + ' / ' + (capabilities?.execution?.max_events || 512) + ' events · ' + $('message-text').value.length + ' / 32 characters'; $('message-preview').classList.toggle('error',false); }
  catch (e) { $('message-preview').textContent = e.message; $('message-preview').classList.toggle('error',true); if (e.input) $(e.input).setAttribute('aria-invalid','true'); }
}
for (const speed of [1,3,6]) {
  const button=$('speed-'+speed);
  if (button) button.onclick=()=>{
    $('message-dot').value=speed;
    $('message-dot').dispatchEvent(new Event('input',{bubbles:true}));
  };
}
if ($('spacing-standard')) $('spacing-standard').onclick=()=>{
  const dfcw=$('message-mode').value==='dfcw';
  $('message-intra').value=dfcw?'0.333333':'1';
  $('message-character').value=dfcw?'1':'3';
  $('message-word').value=dfcw?'3':'7';
  $('message-dot').dispatchEvent(new Event('input',{bubbles:true}));
};
$('message-form').oninput = event => {
  // The select emits input before change. Leave the current draft intact until confirmation.
  if (event?.target===$('cw-enabled') || event?.target===$('message-mode')) return;
  queueCwDraft();
  if (event?.target===$('message-text')) messageTextEdited=true;
  messageEdited=true;
  $('message-result').textContent=messageScheduleReadback?.data.selection?.enabled ? 'Local CW edits. Apply while disabled.' : '';
  messagePreview();
};
$('message-mode').onchange = () => {
  const mode=$('message-mode').value;
  const saved=messageScheduleReadback?.data.drafts[mode] || messageScheduleReadback?.data.profiles[mode];
  if (saved) {
    if (!confirm('Load this modulation’s saved settings and replace the displayed edits?') ||
        !adoptMessageSchedule(false,saved)) {
      $('message-mode').value=displayedMessageMode;
      return;
    }
    appliedMessage=null;
    $('message-result').textContent='Review the saved profile. Apply it while disabled to select it.';
  } else {
    displayedMessageMode=mode;
    messageEdited=true;
    $('message-result').textContent='';
    messagePreview();
  }
  clearTimeout(cwDraftTimer);
};
defaultMessageDraft();
messagePreview();
$('message-form').onsubmit = event => { event.preventDefault(); messageEdited=true; messagePreview(); return action(async () => {
  $('message-result').textContent = ''; $('message-result').classList.toggle('error',false);
  try {
  await saveMessageSchedule();
  } catch (error) {
    $('message-result').textContent = error.message.replace(/[.!?]$/,'') + (error.unconfirmed ? '. Outcome unconfirmed; no action was repeated.' : '.') + ' Your entries are preserved.';
    $('message-result').classList.toggle('error',true); throw error;
  }
}); };
if (typeof setInterval === 'function') setInterval(() => {
  if (!busy && !accessClosing && !(localLocked && localIdentity && !radio) && !reconnectRunning && !restartSent && ((radio && !radio.authenticated && localIdentity) || online || !radio && capabilities)) action(() => refresh(false,true),{background:true});
}, 5000);
if(typeof setInterval==='function') setInterval(consoleTick,1000);
clearConsole('Waiting for a current device observation.'); consoleTick();

action(async () => { await discoverLocal(); accessDiscovered=true; renderAccess(); if (accessCarrier==='certificate' || localAuthenticated) await refresh(true); else if (radio) await refresh(true); },{background:true});

function readPins() {
  const f = $('config').elements;
  const si=f.rf_engine?.value==='i2c';
  return {engine:si?'i2c':'direct',rf_gp:si || f.rf_gp.value===''?null:Number(f.rf_gp.value),i2c_pair:si?si5351Editor?.pair():null,
    button_gp:f.button_gp.value === '' ? null : Number(f.button_gp.value),
    amplifier_gp:supportsAmplifier() && f.amplifier_gp.value !== '' ? Number(f.amplifier_gp.value) : null,
    ...(supportsAmplifier() ? {amplifier_active_high:f.amplifier_active_high.value === 'true'} : {}),
    lpf_gps:[],indicator:f.indicator.value,
    indicator_gp:f.indicator.value === 'external' ? Number(f.indicator_gp.value) : null,
    indicator_active_high:f.indicator_active_high.value === 'true'};
}
function pinOptions(select, role, nullable) {
  const selected = select.value;
  const owners = pinOwners(readPins(), role,si5351Editor?.pinAssignments());
  const options = nullable ? [new Option('Disabled','')] : role==='RF output' ? [new Option('Choose RF GPIO','')] : [];
  for (const gp of pinChoices?.eligible_gps || []) {
    const filterOwner=filterSaved?.selectors.find(o=>o.gp===gp);
    const owner = owners.get(gp) || (filterOwner ? 'selector '+filterOwner.name : '');
    const option = new Option('GP' + gp + (owner ? ' — used by ' + owner : ''),String(gp));
    option.disabled = Boolean(owner); options.push(option);
  }
  select.replaceChildren(...options); select.value = selected;
  if (select.selectedOptions[0]?.disabled && (readPins().engine==='i2c' || filterSaved?.selectors.some(o=>String(o.gp)===selected))) {
    select.setAttribute('aria-invalid','true');
    return; // Preserve a conflicting pin draft for explicit correction.
  }
  if(role==='RF output' && !selected) return;
  if (!select.value || select.selectedOptions[0]?.disabled) {
    const available = options.find(option => !option.disabled);
    if (available) select.value = available.value;
  }
}
function lockPins() {
  syncRfEngine();
  if (!pinChoices) return;
  const f = $('config').elements;
  if(f.rf_engine?.value!=='i2c') pinOptions(f.rf_gp,'RF output',false);
  pinOptions(f.button_gp,'Switch',true);
  pinOptions(f.amplifier_gp,'Amplifier',true);
  pinOptions(f.indicator_gp,'Indicator',false);
  f.indicator_gp.disabled = f.indicator.value !== 'external';
  f.indicator_active_high.disabled = f.indicator.value !== 'external';
  f.amplifier_gp.disabled = !supportsAmplifier();
  f.amplifier_active_high.disabled = !supportsAmplifier() || f.amplifier_gp.value === '';
}
function fillPins(plan) {
  const f = $('config').elements;
  const p = plan || {rf_gp:2,button_gp:14,amplifier_gp:null,amplifier_active_high:false,indicator:'onboard_led',indicator_gp:null,indicator_active_high:true};
  if(f.rf_engine) f.rf_engine.value=p.engine || 'direct';
  const gps = pinChoices?.eligible_gps || [2,14];
  for (const key of ['rf_gp','button_gp','amplifier_gp','indicator_gp']) {
    const optional = key === 'button_gp' || key === 'amplifier_gp';
    const previous=f[key].value;
    const options = optional ? [new Option('Disabled','')] : key==='rf_gp' ? [new Option('Choose RF GPIO','')] : [];
    f[key].replaceChildren(...options,...gps.map(gp=>new Option('GP'+gp,String(gp))));
    f[key].value = key==='rf_gp' && p.engine==='i2c' ? previous : p[key] === null ? (optional ? '' : '0') : String(p[key]);
  }
  f.indicator.value = p.indicator;
  f.indicator_active_high.value = String(p.indicator_active_high ?? true);
  f.amplifier_active_high.value = String(p.amplifier_active_high ?? true);
  $('pin-settings').disabled = !pinChoices;
  $('amplifier-pin-settings').disabled = !pinChoices;
  lockPins();
}
for (const key of ['rf_engine','rf_gp','button_gp','amplifier_gp','indicator','indicator_gp']) $('config').elements[key].addEventListener('change',lockPins);

// Local clipboard presentation remains usable inside authentication-locked
// fieldsets. Only verified hostname readback supplies its device context.
function renderHostnameLink() {
  const panel=$('hostname-link-panel');
  if(!panel)return;
  const context=hostnameCopyAttempt?.target || hostnameCopyReadback?.target;
  const draft=hostnameDraft && !hostnameUncertain && !hostnameCopyAttempt;
  const label=$('hostname-input').value;
  let name=hostnameCopyAttempt?.name || (draft ?
    (/^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?$/.test(label) ? label.toLowerCase()+'.local' : null) : hostnameCopyReadback?.saved);
  if(!context || localIdentity && context.device_id!==localIdentity.device_id ||
     snapshot?.job.boot_id && context.boot_id!==snapshot.job.boot_id)name=null;
  const intended=Boolean(hostnameCopyAttempt || draft);
  let value='';
  if(name)try {
    const destination=new URL(globalThis.location.href);
    if(!['http:','https:'].includes(destination.protocol))throw Error('Unsupported page address');
    destination.username='';destination.password='';destination.hostname=name;
    destination.pathname='/';destination.search='';destination.hash='';
    value=destination.href;
  }catch { /* An unavailable address never becomes a guessed link. */ }
  const key=JSON.stringify([context?.device_id,context?.boot_id,value,intended]);
  if(key!==hostnameCopyKey) {
    hostnameCopyKey=key;++hostnameCopyEpoch;$('hostname-copy-status').textContent='';
  }
  hostnameCopyUrl=value;
  if($('hostname-link-url').textContent!==value)$('hostname-link-url').textContent=value;
  const copy=$('hostname-copy');
  if(value)copy.href=value;else copy.removeAttribute('href');
  copy.setAttribute('aria-disabled',String(!value || hostnameCopyPending || submissions.suspended));
  $('hostname-link-state').textContent=!value ? 'Link unavailable. Read the hostname settings or enter a valid hostname.' :
    intended ? 'Intended address. The saved result has not been confirmed for this name.' :
      'Saved address last confirmed on this page. Name discovery and reachability are not confirmed.';
}
async function copyHostnameLink(event) {
  event.preventDefault();
  const allowed=()=>!submissions.suspended && (!submissions.pending || submissions.token?.background===true);
  if(hostnameCopyPending || !allowed())return;
  renderHostnameLink();
  if(!hostnameCopyUrl)return;
  const captured=hostnameCopyEpoch,value=hostnameCopyUrl,focused=document.activeElement;
  const current=()=>captured===hostnameCopyEpoch && allowed() &&
    !$('hostname-link-panel').closest?.('[hidden],details:not([open])');
  const select=()=>{
    try {
      const selection=document.getSelection(),range=document.createRange();
      range.selectNodeContents($('hostname-link-url'));selection.removeAllRanges();selection.addRange(range);
      $('hostname-link-url').focus({preventScroll:true});
      return true;
    }catch { return false; }
  };
  hostnameCopyPending=true;renderHostnameLink();$('hostname-copy-status').textContent='';
  try {
    if(globalThis.isSecureContext && globalThis.navigator?.clipboard?.writeText)await navigator.clipboard.writeText(value);
    else {
      const selection=document.getSelection(),ranges=Array.from({length:selection.rangeCount},(_,i)=>selection.getRangeAt(i).cloneRange());
      if(!select())throw Error('Selection unavailable');
      if(!document.execCommand?.('copy'))throw Error('Copy unavailable');
      if(current()) { selection.removeAllRanges();ranges.forEach(range=>selection.addRange(range));focused?.focus({preventScroll:true}); }
    }
    if(current())$('hostname-copy-status').textContent='Link copied';
  }catch {
    if(current()) {
      if(document.activeElement===focused || document.activeElement===$('hostname-link-url'))select();
      $('hostname-copy-status').textContent='Could not copy automatically. Select and copy this link.';
    }
  }finally { hostnameCopyPending=false;renderHostnameLink(); }
}
if($('hostname-copy')) {
  $('hostname-copy').onclick=copyHostnameLink;
  $('hostname-copy').addEventListener('keydown',event=>{if(event.key===' ')event.preventDefault();});
  $('hostname-copy').addEventListener('keyup',event=>{if(event.key===' '){event.preventDefault();$('hostname-copy').click();}});
}
// P15.10: metadata never derives from the address bar, draft or browser storage.
function markTitleStale() { pageIdentity.stale(); }
function parseReturnReceipt() {
  const hash = globalThis.location?.hash || '';
  if (!hash.startsWith('#hostname-return=')) return;
  const args = new URLSearchParams(hash.slice(1));
  const value = args.get('hostname-return');
  try {
    const r = JSON.parse(value);
    if (value.length > 320 || Object.keys(r).sort().join(',') !== 'boot,device,name' ||
        !/^[0-9a-f]{32}$/.test(r.device) || !/^[0-9a-f]{32}$/.test(r.boot) ||
        canonicalHostname(r.name) !== r.name) throw new Error('Invalid return context');
    returnReceipt = r; restartSent = true;
  } catch { $('restart-status').textContent = 'Invalid hostname return context. Open the Pico directly and verify its identity.'; }
}
function checkReturningDevice(device) {
  if (returnReceipt && returnReceipt.device !== device || consumerAttempt && consumerAttempt.device !== device)
    throw new Error('This is a different Pico. Do not enter its password. Return to the original Pico by IP or setup Wi-Fi.');
}
const presentationTitle = () => pageIdentity.readPublic(localIdentity,fetch);
function showContinuation(expected) {
  const link = $('hostname-continue');
  // A navigation carries bounded nonsecret expectations, never login credentials.
  const destination = new URL(globalThis.location.href);
  destination.username = ''; destination.password = '';
  destination.hostname = expected.name;
  destination.pathname = '/station';
  destination.search = '';
  destination.hash = new URLSearchParams({'hostname-return':JSON.stringify(expected)}).toString();
  link.href = destination.href; link.hidden = false;
  link.textContent = 'Continue at ' + expected.name + ' (sign in again)';
}
async function readHostname(token = pageIdentity.request()) {
  const context = snapshot;
  let result;
  try { result = await api('hostname'); }
  catch (error) {
    if (error.code !== 'not_found') throw error;
    // Legacy engineering status lacks a full ID; obtain the existing member target.
    let member;
    try { member=(await readApplication()).data.target; }
    catch (e) { if(e.code !== 'not_found') throw e; pageIdentity.unavailable(token); return null; }
    if (!pageIdentity.current(token)) return null;
    if (member?.boot_id !== context?.job.boot_id || localIdentity && member.device_id !== localIdentity.device_id)
      throw new Error('Device context changed while reading identity.');
    checkReturningDevice(member.device_id);
    const name=context?.network.configured_hostname;
    if (canonicalHostname(name) === name) {
      if(!pageIdentity.observe(token,member,name,{authenticated:accessAuthenticated(),publicRead:Boolean(radio&&!radio.authenticated)})) throw new Error('Device identity changed.');
    }
    else pageIdentity.unavailable(token,member);
    return null;
  }
  if (!pageIdentity.current(token)) return null;
  const d = result.data;
  if (d.schema !== 'hostname' || !/^[0-9a-f]{32}$/.test(d.target?.device_id) ||
      d.target.boot_id !== context?.job.boot_id ||
      radio && d.target.boot_id !== localIdentity?.boot_id ||
      localIdentity && d.target.device_id !== localIdentity.device_id ||
      ![d.saved,d.active,d.default].every(n=>canonicalHostname(n) === n) ||
      typeof d.writable !== 'boolean' || typeof d.pending_restart !== 'boolean' ||
      d.pending_restart !== (d.saved !== d.active) || typeof d.reason !== 'string')
    throw new Error('Hostname state could not be verified. Your draft is preserved.');
  checkReturningDevice(d.target.device_id);
  if (!pageIdentity.observe(token,d.target,d.active,{authenticated:accessAuthenticated(),publicRead:Boolean(radio&&!radio.authenticated),pending:d.pending_restart,saved:d.saved}))
    throw new Error('Device identity changed while reading hostname.');

  if (hostnameState && (hostnameState.target.device_id !== d.target.device_id ||
      hostnameState.target.boot_id !== d.target.boot_id || hostnameState.saved !== d.saved)) cancelReconnect();
  hostnameState = d; hostnameState.revision = result.revision;
  if (hostnameUncertain) hostnameReviewReady = true;
  if (!hostnameDraft) $('hostname-input').value = d.active.slice(0, -6);
  hostnameCopyReadback={target:{...d.target},saved:d.saved,active:d.active};hostnameCopyAttempt=null;
  renderHostnameLink();
  $('hostname-status').textContent = 'Active: ' + d.active + '. Saved: ' + d.saved + '. ' +
    (d.pending_restart ? 'Restart is required to use the new address. This page may disconnect; sign in again when the Pico returns.' :
      d.writable ? 'The saved address is active for this boot.' : d.reason === 'credential_bound_deployment' ?
        'This engineering name requires matching replacement credentials.' : 'Hostname settings are unavailable. Read saved state before another save.');
  if (d.pending_restart) showContinuation({device:d.target.device_id,boot:d.target.boot_id,name:d.saved});
  else { $('hostname-continue').hidden=true; $('hostname-continue').href=''; }
  if (returnReceipt) {
    if (!accessAuthenticated()) $('restart-status').textContent = 'Sign in to confirm the same Pico, new boot, and saved hostname.';
    else if (d.target.boot_id === returnReceipt.boot) $('restart-status').textContent = 'The original boot is still running. Restart has not been observed.';
    else if (d.active !== returnReceipt.name || d.saved !== returnReceipt.name)
      $('restart-status').textContent = 'A new boot was observed, but the intended hostname is not applied. Check saved settings.';
    else {
      $('restart-status').textContent = 'Same Pico and new boot confirmed. Hostname applied: ' + d.active +
        '.';
      returnReceipt = null; restartSent = false;
      if (globalThis.location?.hash.startsWith('#hostname-return=')) globalThis.WsprryPicoSections?.hostnameReturn();
      consoleState('Reset confirmed','Authenticated observation confirms the same Pico and a new boot.');
      globalThis.history?.replaceState(history.state,'',globalThis.location.pathname + globalThis.location.search);
    }
  }
  return d;
}
function cancelReconnect() {
  ++reconnectEpoch;
  reconnectRunning = false;
  if(restartSent) consoleState('Reset unconfirmed','Connection checks stopped. Sign in and read the same Pico and a new boot to confirm reset.');
  $('restart-cancel').hidden = true;
}
async function monitorRestart(expected) {
  cancelReconnect(); const token = reconnectEpoch; reconnectRunning = true;
  consoleState('Reset unconfirmed · reconnecting','Checking for the same Pico and a new boot. Authentication is required to confirm recovery.');
  $('restart-cancel').hidden = false;
  const deadline = Date.now() + 90000;
  while (token === reconnectEpoch && Date.now() < deadline) {
    for (let remaining=2; remaining>0; --remaining) {
      $('restart-status').textContent = 'Restart requested or outcome unknown. Next connection check in ' + remaining +
        ' seconds. You can cancel checks or continue at the saved hostname. Sign in again to verify the applied name.';
      await new Promise(resolve=>setTimeout(resolve,1000));
      if (token !== reconnectEpoch) return;
      if (Date.now() >= deadline) break;
    }
    if (Date.now() >= deadline) break;
    try {
      const observed = radio ? await radio.identity(Math.max(1, Math.min(5000, deadline - Date.now()))) : (await api('hostname','GET',undefined,undefined,2000)).data.target;
      if (token !== reconnectEpoch) return;
      checkReturningDevice(observed.device_id);
      if (observed.boot_id !== expected.boot) {
        cancelReconnect();
        if (!radio) { operationsTarget=null; capabilitiesBoot=null; capabilities=null; await refresh(false); return; }
        $('restart-status').textContent = 'A new boot was observed. Sign in again to verify the same Pico and applied hostname. Your drafts remain in this tab.';
        return;
      }
    } catch (error) {
      if (returnReceipt && /different Pico/.test(error.message)) {
        cancelReconnect(); $('restart-status').textContent = error.message; return;
      }
    }
  }
  if (token === reconnectEpoch) {
    cancelReconnect();
    $('restart-status').textContent = 'Restart could not be confirmed within 90 seconds. Continue at the saved hostname, use the current IP, or join setup Wi-Fi at 192.168.4.1. A duplicate name or certificate error needs correction. No additional restart was sent.';
  }
}
$('hostname-form').onsubmit = event => { event.preventDefault(); return action(async()=> {
  cancelReconnect();
  const label = $('hostname-input').value;
  const name = /^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?$/.test(label) ? label.toLowerCase() + '.local' : null;
  if (!name) { $('hostname-input').setAttribute('aria-invalid','true');$('hostname-error').textContent='Use 1–63 letters, digits, or hyphens; start and end with a letter or digit. Dots are not allowed.';throw new Error($('hostname-error').textContent); }
  if (hostnameUncertain || !hostnameState?.writable) throw new Error('Read the saved hostname before another save.');
  const expected = hostnameState;
  hostnameUncertain = true;
  hostnameCopyAttempt={target:{...expected.target},name};renderHostnameLink();
  try {
    const result = await api('hostname','PUT',{schema:'hostname',target:expected.target,hostname:name},expected.revision);
    if (result.data.generation === expected.generation) { hostnameUncertain=false; hostnameDraft=false; await readHostname(); return; }
    hostnameDraft = false;
    $('hostname-status').textContent = 'Hostname save accepted as ' + name + '. Active for this boot: ' + expected.active + '. Restart is required. Log in again to read the saved result before restarting.';
    // Profile generations invalidate sessions; never replay this mutation.
    if (!radio) { await readHostname(); hostnameDraft = false; }
    else { await radio.logout().catch(()=>{}); localAuthenticated = false; $('local-login').hidden=false; $('local-logout').hidden=true; controls(false); }
    showContinuation({device:expected.target.device_id,boot:expected.target.boot_id,name});
    if (radio) {
      pageIdentity.observe(pageIdentity.request(),expected.target,expected.active,{authenticated:true,pending:true,saved:name});
      markTitleStale();
      $('local-status').textContent = 'Signed out after saving. Log in to read the saved hostname.';
    }
  } catch (error) {
    $('hostname-status').textContent = error.serverResponse ? 'The Pico refused the hostname save: ' + error.message + '. Your draft is preserved. Refresh to read and review saved state.' : 'Hostname save result is unconfirmed. Your draft is preserved. Log in and refresh to read saved state before another save.';
    throw error;
  }
}); };
$('hostname-default').onclick = () => {
  cancelReconnect();
  if (hostnameState?.writable && confirm('Use the stable default hostname ' + hostnameState.default + '? Save hostname to confirm.')) {
    $('hostname-input').value=hostnameState.default.slice(0, -6); hostnameDraft=true;
    $('hostname-input').setAttribute('aria-invalid','false'); $('hostname-error').textContent='';
    renderHostnameLink();
  }
};
$('hostname-input').addEventListener('input',()=>{hostnameDraft=true;$('hostname-input').setAttribute('aria-invalid','false');$('hostname-error').textContent='';cancelReconnect();renderHostnameLink();});
$('restart-cancel').onclick = () => { cancelReconnect(); $('restart-status').textContent='Reconnect checks canceled. No additional restart was sent. Use the continuation link or refresh after signing in.'; };
for (const id of ['config','consumer-network-form','consumer-station-form','message-form'])
  $(id).addEventListener('input',cancelReconnect);
$('hostname-continue').onclick = event => {
  if (hasUnsavedDraft() &&
      !confirm('Continue to the new address? Unsaved drafts stay in this tab if you cancel. Continuing will discard them; copy anything you need first.')) event.preventDefault();
  else cancelReconnect();
};
globalThis.addEventListener?.('pagehide',()=>{
  ++hostnameCopyEpoch;if($('hostname-copy-status'))$('hostname-copy-status').textContent='';
  submissions.suspend(); clearPasswords(); cancelReconnect();
  if(busy) { accessInterrupted=true; accessClosing=true; beginLocalLock(); }
});
globalThis.addEventListener?.('pageshow',()=>{
  submissions.resume();
  renderHostnameLink();
  if(accessClosing && !busy) void finishLock();
});
parseReturnReceipt();

$('hostname-review').onclick = () => { if (online && hostnameReviewReady && !busy) { hostnameUncertain=false; hostnameReviewReady=false; controls(online); } };

globalThis.addEventListener?.('hashchange',()=>{
  cancelReconnect(); returnReceipt=null; parseReturnReceipt();
  const receipt = readSetupReceipt(globalThis.location?.hash);
  if (receipt) { consumerAttempt=receipt; setupResultKind=receipt.kind; updateSetupReceipt(); globalThis.WsprryPicoSections?.setup(); }
  if ((returnReceipt || consumerAttempt) && localIdentity) {
    try { checkReturningDevice(localIdentity.device_id); }
    catch (error) { clearPasswords(); controls(false); notice(error.message,true); }
  }
});

// Logging owns an independent resource. Explicit readback is required after an
// uncertain save; ordinary status polling never replaces this form's draft.
function loggingControls() {
  const available = online && !accessClosing && !(localLocked && localIdentity && !radio);
  if (!available) {
    loggingSnapshot = null; loggingRevision = ''; ++loggingEpoch;
    if ($('logging-status')) $('logging-status').textContent = 'Logging state is unconfirmed. Unlock controls and read logging settings before editing.';
  }
  udpEditor?.setAvailability(available);
  const idle = available && controlsUnlocked() && snapshot && snapshot.job.owner_id === null && snapshot.job.output_active === false && !['armed','running','failed'].includes(snapshot.job.state);
  // The outer action owns admission. Retain resource eligibility so its nested
  // save can start after the coordinator marks the page busy.
  udpEditor?.setWritable(Boolean(idle));
  if ($('logging-read')) $('logging-read').disabled = !available || uiBusy() || loggingBusy;
  if ($('logging-settings')) $('logging-settings').disabled = !idle || uiBusy() || loggingBusy || !loggingSnapshot;
}
async function readLogging() {
  if (loggingBusy || !online) return;
  const epoch = loggingEpoch;
  loggingBusy = true;
  loggingControls();
  if ($('logging-settings')) $('logging-settings').disabled = true;
  try {
    const result = await api('logging');
    if (epoch !== loggingEpoch || !online) return;
    const value = result.data;
    if (value.schema !== 'logging' || value.target?.scope !== 'member' ||
        !/^[0-9a-f]{32}$/.test(value.target?.device_id || '') || !/^[0-9a-f]{32}$/.test(value.target?.boot_id || '') ||
        typeof value.saved?.enabled !== 'boolean' || !Number.isInteger(value.saved?.maximum_severity) ||
        value.saved.maximum_severity < 0 || value.saved.maximum_severity > 7 ||
        typeof value.active?.enabled !== 'boolean' || typeof value.active?.streaming !== 'boolean' ||
        !/^(0|[1-9][0-9]{0,19})$/.test(value.active?.dropped || '') || !result.revision)
      throw new Error('This firmware does not support USB logging settings.');
    loggingSnapshot = result.data; loggingRevision = result.revision;
    if(!loggingEdited) { $('logging-enabled').checked = result.data.saved.enabled; $('logging-severity').value = String(result.data.saved.maximum_severity); }
    $('logging-status').textContent = `Saved: ${result.data.saved.enabled ? 'enabled' : 'disabled'}. Active: ${result.data.active.enabled ? 'enabled' : 'disabled'}; Logging port ${result.data.active.connected ? 'connected' : 'disconnected'}; stream ${result.data.active.streaming ? 'started' : 'stopped'}; ${result.data.active.dropped} dropped events. WsprryPi starts its own collection session.`;
    $('logging-settings').disabled = !controlsUnlocked();
  } catch (error) { loggingSnapshot = null; $('logging-status').textContent = error.message; }
  finally { loggingBusy = false; loggingControls(); }
}
$('logging-read')?.addEventListener('click', () => action(readLogging,{message:'Reading USB logging settings.'}));
$('logging-settings')?.addEventListener('input',()=>{loggingEdited=true;});
$('logging-form')?.addEventListener('submit', event => {
  event.preventDefault();
  return action(async () => {
  if (loggingBusy || !loggingSnapshot) return;
  const expected = loggingSnapshot;
  loggingSnapshot = null; loggingBusy = true; $('logging-settings').disabled = true;
  try {
    await api('logging','PUT',{schema:'logging',target:expected.target,
      logging:{enabled:$('logging-enabled').checked,maximum_severity:Number($('logging-severity').value)}},loggingRevision);
    loggingEdited = false; loggingBusy = false; await readLogging();
  } catch (error) {
    $('logging-status').textContent = 'Save unconfirmed. Read logging settings and review saved state before another save. ' + error.message;
  } finally { loggingBusy = false; loggingControls(); }
  },{message:'Saving USB logging settings.'});
});

// UDP settings are independent from USB logging and ordinary configuration saves.
udpEditor = globalThis.WsprryUdp.mount($('udp-logging-controls'), {
  run: fn => action(fn,{message:'Reading or updating UDP logging.'}),
  exchange: async (path,method='GET',body,etag) => { const r=await api(path,method,body,etag); return {value:r.data,revision:r.revision}; },
  context: () => accessEpoch
});

async function loadAllSettings() {
  loadingSettings=true;
  try {
    controls(true);
    for(const [editor,field] of [[grayLineEditor,'solar-1-status'],[filterEditor,'filter-selector-controls'],[timingEditor,'amplifier-timing-status'],[frequencyEditor,'standalone-frequency-status'],[calibrationEditor,'rf-calibration-status'],[ntpTimeoutEditor,'ntp-timeout-status'],[driveEditor,'gpio-drive-status']]) {
      try { await editor?.load(); } catch(error) { consolePut(field,error.message); }
    }
    let bootPins;
    try { const h=await api('hardware'); const value=checkedHardware(h); bootPins=value.active; if(value.saved && !dirty && !progressEdits.has('pins')) fillPins(value.saved); } catch(error) { consolePut('pins-status',error.message); }
    if(WsprryControl.supported('si5351',capabilities?.si5351) && si5351Editor) {
      try {
        const observation=await api('si5351');
        const target={scope:'member',device_id:localIdentity?.device_id || operationsTarget?.device_id,boot_id:snapshot?.job.boot_id};
        if(observation.data?.execution_engine !== capabilities.execution.engine || !WsprrySi5351.readback(observation.data,target) || !observation.revision) throw Error('Si5351 readback is malformed or belongs to another Pico or boot.');
        si5351Editor.observation(observation.data,bootPins);
      } catch(error) {consolePut('pins-status',error.message);}
    }
    if(controlsUnlocked() && WsprryControl.supported('gps',capabilities?.gps) && gpsEditor) {
      try {
        const observation=await api('gps');
        const target={scope:'member',device_id:localIdentity?.device_id || operationsTarget?.device_id,boot_id:snapshot?.job.boot_id};
        if(!WsprryGps.readback(observation.data,target) || !observation.revision) throw Error('GPS readback is malformed or belongs to another Pico or boot.');
        gpsEditor.observation(observation.data);
      } catch(error) {consolePut('pins-status',error.message);}
    }
    if(!messageEdited && messageScheduleReadback?.data.saved) adoptMessageSchedule(false);
    if(WsprryControl.supported('logging',capabilities?.logging)) await readLogging();
    try { await udpEditor?.read(); } catch(error) { notice(error.message,true); }
    settingsLoadedBoot=snapshot?.job.boot_id || null;
  } finally { loadingSettings=false; controls(online); }
}

function checkedHardware(result) {
  const v=result.data, amplifier=supportsAmplifier();
  const keys=(value,names)=>value && typeof value==='object' && !Array.isArray(value) && Object.keys(value).sort().join(',')===names.split(',').sort().join(',');
  const decimal=value=>typeof value==='string' && /^(0|[1-9][0-9]{0,19})$/.test(value) && BigInt(value)<=18446744073709551615n;
  const gp=value=>Number.isInteger(value) && (value>=0 && value<=22 || value>=26 && value<=28);
  const pins=value=>value===null || keys(value,'engine,rf_gp,button_gp,i2c_pair,amplifier_gp,lpf_gps,indicator,indicator_gp,indicator_active_high'+(amplifier?',amplifier_active_high':'')) &&
    ['direct','i2c'].includes(value.engine) && (value.rf_gp===null || gp(value.rf_gp)) && (value.i2c_pair===null || Number.isInteger(value.i2c_pair) && value.i2c_pair>=0 && value.i2c_pair<12) && Array.isArray(value.lpf_gps) && value.lpf_gps.length<=26 && value.lpf_gps.every(gp) && (value.button_gp===null || gp(value.button_gp)) && (value.amplifier_gp===null || gp(value.amplifier_gp)) &&
    ['onboard_led','external','disabled'].includes(value.indicator) && (value.indicator_gp===null || gp(value.indicator_gp)) && typeof value.indicator_active_high==='boolean' &&
    (!amplifier || typeof value.amplifier_active_high==='boolean');
  if(!keys(v,'schema,target,saved,saved_generation,active,active_revision,pending_restart,application_error,execution_engine,storage_healthy'+(amplifier?',gpio_drive':'')) ||
    v.schema!==(amplifier?'hardware':'hardware') || !keys(v.target,'scope,device_id,boot_id') ||
    v.target.scope!=='member' || v.target.device_id!==(localIdentity?.device_id || operationsTarget?.device_id) || v.target.boot_id!==snapshot?.job.boot_id ||
    !pins(v.saved) || !pins(v.active) || !(v.saved_generation===null || decimal(v.saved_generation)) ||
    !(v.active_revision===null || typeof v.active_revision==='string' && /^[0-9a-f]{64}$/.test(v.active_revision)) ||
    typeof v.pending_restart!=='boolean' || typeof v.storage_healthy!=='boolean' || ![null,'output_disable_failed'].includes(v.application_error) ||
    typeof v.execution_engine!=='string' || v.execution_engine.length>64 || !result.revision ||
    (amplifier && (!WsprryGpioDrive.valid(v.gpio_drive) || JSON.stringify(v.gpio_drive.target)!==JSON.stringify(v.target))))
    throw new Error('Pin readback is malformed or belongs to a different Pico or boot.');
  return v;
}

function amplifierPinsChanged() {
  if(!supportsAmplifier() || !currentConfig?.pins) return false;
  const pins=readPins();
  return ['amplifier_gp','amplifier_active_high'].some(key=>pins[key]!==currentConfig.pins[key]);
}
for (const id of ['pin-settings','amplifier-pin-settings','automatic-beacon-settings']) $(id).addEventListener('input',event=>{dirty=true;editedProgress(event);showDraftComparison();timingEditor?.notify();});
$('automatic-beacon-settings').addEventListener('input',()=>consolePut('beacon-policy-status',''));
async function saveRadioPins(amplifierOnly=false) {
  if(writeState!=='ready') throw new Error('Read and review saved settings before saving pins.');
  const draft=readPins();
  if(!amplifierOnly && draft.engine==='direct' && draft.rf_gp===null) throw Error('Choose the direct RF GPIO before saving.');
  let siDraft=null;
  if(!amplifierOnly && draft.engine==='i2c') {
    if(!WsprryControl.supported('si5351',capabilities?.si5351)) throw Error('This Pico does not advertise the current Si5351 controls. Read resources again.');
    siDraft=si5351Editor.validate(draft,filterSaved?.selectors || []).settings;
  }
  const gpsDraft=amplifierOnly ? null : gpsEditor?.read(draft,siDraft || currentConfig?.si5351,
    filterSaved?.selectors || [],currentConfig?.gps?.daylight ?? WsprryGps.defaults.daylight);
  if(siDraft?.automatic_calibration && (!gpsDraft?.enabled || !gpsDraft?.pairing_qualified)) throw Error('Si5351 automatic correction requires enabled GPS with a validated UTC/PPS association.');
  const path='hardware';
  const before=await api(path);
  if(before.revision!==revision) { requireReadback(); throw new Error('Saved settings changed. Read and review them before saving pins.'); }
  checkedHardware(before);
  const pins=amplifierOnly ? {...before.data.saved,amplifier_gp:draft.amplifier_gp,amplifier_active_high:draft.amplifier_active_high} : draft;
  if(amplifierOnly && !before.data.saved) throw new Error('Read complete saved pins before saving amplifier config.');
  try {
    if(!amplifierOnly && (pins.engine==='i2c' || currentConfig?.si5351 || gpsDraft || currentConfig?.gps)) {
      const patch={pins};
      if(gpsDraft)patch.gps=gpsDraft;
      if(pins.engine==='i2c') {
        if(!WsprryControl.supported('si5351',capabilities?.si5351)) throw Error('This Pico does not advertise the current Si5351 controls. Read resources again.');
        patch.si5351=siDraft;
        if(!WsprrySi5351.allocation(patch.si5351,pins,filterSaved?.selectors || [])) throw Error('The Si5351 pair, loopback, gate and other GPIO roles conflict. Choose separate pins before saving.');
      }
      const result=await api('config/update','POST',{schema:'config-update',target:before.data.target,mode:'merge',config:patch},before.revision);
      const equal=(a,b)=>a && b && Object.keys(a).sort().join(',')===Object.keys(b).sort().join(',') && Object.keys(a).every(k=>JSON.stringify(a[k])===JSON.stringify(b[k]));
      if(!validSavedConfig(result.data.config) || !equal(result.data.config.pins,pins) ||
         patch.si5351 && !equal(result.data.config.si5351,patch.si5351) ||
         patch.gps && !equal(result.data.config.gps,patch.gps)) throw Error('Saved readback did not confirm the RF engine draft.');
      const confirmed=await reconcileConfirmedSettings(result,before.data.target,'RF engine settings saved. Restart Pico explicitly to activate them.');
      consolePut('pins-status','RF engine settings saved. Restart Pico explicitly to activate them.');
      if(confirmed) await refresh();
      return;
    }
    const result=await api(path,'PUT',{schema:before.data.schema,target:before.data.target,pins},before.revision);
    checkedHardware(result);
    if(result.data.schema!==before.data.schema || JSON.stringify(result.data.target)!==JSON.stringify(before.data.target) ||
       Object.keys(result.data.saved || {}).sort().join(',')!==Object.keys(pins).sort().join(',') ||
       Object.keys(pins).some(key=>JSON.stringify(result.data.saved[key])!==JSON.stringify(pins[key]))) throw new Error('Pin readback did not confirm the saved draft.');
    currentConfig={...currentConfig,pins};
    if(Object.keys(draft).every(key=>JSON.stringify(draft[key])===JSON.stringify(pins[key]))) progressEdits.delete('pins');
    const confirmed=await reconcileConfirmedSettings(result,before.data.target,'Radio pins saved. Reset Pico explicitly to activate them.');
    consolePut('pins-status','Radio pins saved. Reset Pico explicitly to activate them.');
    if(amplifierOnly && !confirmed) throw new Error('Amplifier pin save needs saved-state review before saving timing.');
    if(!amplifierOnly) await refresh();
  } catch(error) { requireReadback(); consolePut('pins-status','Read saved settings and review the pin result before another save. '+error.message); throw error; }
}
$('save-pins').onclick=()=>action(()=>saveRadioPins());
$('save-beacon-policy').onclick=()=>action(async()=>{
  if(writeState!=='ready' || !currentConfig) throw Error('Read and review saved settings before saving the beacon schedule.');
  consolePut('beacon-policy-status','');
  const gps=gpsEditor.readBeacon(currentConfig.gps);
  const before=await api('hardware');
  if(before.revision!==revision) { requireReadback(); throw Error('Saved settings changed. Read and review them before saving the beacon schedule.'); }
  checkedHardware(before);
  if(!currentConfig.gps && gps===null) {
    consolePut('beacon-policy-status','Beacon schedule is already set to 24 hours.');
    return;
  }
  try {
    const result=await api('config/update','POST',{schema:'config-update',target:before.data.target,mode:'merge',config:{gps}},before.revision);
    const confirmed=checkedConfig(result,false).gps;
    if(gps===null ? confirmed!=null :
      !WsprryGps.valid(confirmed) || Object.keys(gps).some(key=>gps[key]!==confirmed[key]))
      throw Error('Saved readback did not confirm the beacon schedule.');
    const reconciled=await reconcileConfirmedSettings(result,before.data.target,'Beacon schedule saved.');
    if(reconciled) {
      await refresh();
      consolePut('beacon-policy-status',snapshot?.standalone.reboot_required
        ? 'Beacon schedule saved. Restart the Pico to apply it.' : 'Beacon schedule saved.');
    }
  } catch(error) { requireReadback(); throw error; }
});
async function applyWsprProgress() {
  if(!savedProgress || writeState!=='ready' || !currentConfig) throw new Error('Read and review saved WSPR settings before applying.');
  const fields=savedProgress.data.fields, patch={};
  for(const key of ['schedules','expires_utc_s']) if(Object.hasOwn(fields,key)) patch[key]=fields[key];
  if(!Object.keys(patch).length) throw new Error('No saved WSPR changes to apply.');
  const before=await readApplication();
  if(before.revision!==savedProgress.revision) { requireReadback(); throw new Error('Saved WSPR settings changed. Read and review them again.'); }
  const result=await api('config/update','POST',{schema:'config-update',target:before.data.target,mode:'merge',config:patch},before.revision);
  const confirmed=await reconcileConfirmedSettings(result,before.data.target,'Saved WSPR configuration applied. Radio pin drafts are unchanged.');
  await refresh();
  if(confirmed) for(const key of ['schedules','expires_utc_s']) {
    const outcome=$('progress-error-settings-'+key);
    if(outcome && !progressEdits.has(key)) {outcome.textContent='Saved value applied.';outcome.classList.toggle('error',false);}
  }
}

// Field time uses the existing serialized request owner. Automatic observations
// do not renew authentication and cannot enable schedules or acquire RF ownership.
let fieldAccessState = null, fieldAccessRevision = null, fieldAccessEdited = false;
let lastBrowserTimeRefresh = 0;
function fieldTimeSupported() {
  return radio && radio.authenticated && capabilities &&
    WsprryControl.supported('field_access', capabilities.field_access);
}
function checkedField(value, schema, fields) {
  const expected = ['contract','schema','target',...fields].sort().join(',');
  if (!value || Object.keys(value).sort().join(',') !== expected ||
      value.contract !== WsprryControl.contract || value.schema !== schema ||
      !value.target || Object.keys(value.target).sort().join(',') !== 'boot_id,device_id,scope' ||
      value.target.scope !== 'member' || value.target.device_id !== localIdentity?.device_id ||
      value.target.boot_id !== localIdentity?.boot_id)
    throw new Error('Field observation changed or is malformed. Read saved settings again.');
  return value;
}
async function readFieldAccess() {
  if (!fieldTimeSupported()) return;
  fieldAccessState = null; fieldAccessRevision = null;
  const result = await api('consumer/field');
  const value = checkedField({...result.data,contract:WsprryControl.contract},'field-access',['enabled','storage_healthy']);
  if (typeof value.enabled !== 'boolean' || value.storage_healthy !== true || !result.revision)
    throw new Error('Field settings are unavailable. Check storage and read again.');
  fieldAccessState = value; fieldAccessRevision = result.revision;
  if (!fieldAccessEdited) $('field-access-enabled').checked = value.enabled;
  $('field-access-settings').disabled = !controlsUnlocked();
  $('field-access-status').textContent = value.enabled ? 'Field Wi-Fi stays available across restarts.' : 'Field Wi-Fi is off. Automatic outage recovery remains available.';
}
async function updateFieldTime(readSettings = false) {
  if ($('field-access-settings')) $('field-access-settings').disabled = !fieldTimeSupported() || !controlsUnlocked();
  if (!fieldTimeSupported()) return;
  if (readSettings) await readFieldAccess();
  if (radio.context?.interface !== 'ap' || document.hidden) return;
  const now = Date.now();
  if (lastBrowserTimeRefresh && now >= lastBrowserTimeRefresh && now-lastBrowserTimeRefresh < 30000) return;
  lastBrowserTimeRefresh = now;
  const read = async (path, method='GET', body) => {
    // Use the normal bounded request deadline. A short time-only fetch timeout
    // can discard an already accepted sequence and retire a fresh AP login.
    // The Pico independently rejects stale samples; waiting does not grant UTC.
    const response = await radio.request(path,method,body);
    const value = await response.json();
    if (!response.ok) throw new Error(value.error?.code || 'Browser time update was not accepted');
    return checkedField(value,'browser-time',['source','clock_state','age_ns','uncertainty_ns','disagreement']);
  };
  try {
    let status = await read('consumer/time');
    if (!['synchronized','holdover','unsynchronized'].includes(status.clock_state) ||
        !['none','network','controller','browser','gps','disagreement'].includes(status.source) ||
        !/^(0|[1-9][0-9]{0,19})$/.test(status.age_ns) ||
        !/^(0|[1-9][0-9]{0,19})$/.test(status.uncertainty_ns) || typeof status.disagreement !== 'boolean')
      throw new Error('Invalid time observation');
    if (['none','browser','disagreement'].includes(status.source)) {
      const nonce = requestId(), target = status.target;
      await read('consumer/time/challenge','POST',{schema:'browser-time-challenge',target,nonce});
      status = await read('consumer/time/submit','POST',{schema:'browser-time-sample',target,
        sample:{nonce,utc_ns:(BigInt(Date.now())*1000000n).toString()}});
    }
    const labels = {gps:'Using GPS/PPS time',browser:'Using browser time',network:'Using network time',controller:'Using controller time',none:'Waiting for usable time',disagreement:'Time sources disagree'};
    $('browser-time-status').textContent = labels[status.source] + ' · ' + status.clock_state +
      ` · last sample ${(Number(status.age_ns)/1e9).toFixed(0)} seconds ago · estimated uncertainty ±${(Number(status.uncertainty_ns)/1e6).toFixed(1)} ms.` +
      (status.source==='browser' ? ' Time supplied by this device’s clock. Without refresh, holdover lasts up to one hour. Estimated UTC uncertainty is shown for your judgment.' : '');
  } catch (error) {
    $('browser-time-status').textContent = 'Fresh browser time is unavailable. The Pico retains its clock within holdover limits. ' + error.message;
    lastBrowserTimeRefresh = now-25000;
  }
}
$('field-access-enabled')?.addEventListener('change',()=>{fieldAccessEdited=true;});
$('field-access-read')?.addEventListener('click',()=>action(readFieldAccess,{message:'Reading saved field access.'}));
$('field-access-form')?.addEventListener('submit',event=>{
  event.preventDefault();
  return action(async()=>{
    if (!fieldAccessState || !fieldAccessRevision || !controlsUnlocked()) throw new Error('Read saved field access before saving.');
    const target=fieldAccessState.target, revision=fieldAccessRevision;
    fieldAccessState=null; fieldAccessRevision=null;
    try {
      await api('consumer/field','PUT',{schema:'field-access',target,enabled:$('field-access-enabled').checked},revision);
      fieldAccessEdited=false; await readFieldAccess();
    } catch(error) {
      $('field-access-status').textContent='Save unconfirmed. Read saved field access and review it before another save. '+error.message;
      throw error;
    }
  },{message:'Saving field access. The Wi-Fi connection may close after confirmation.'});
});
