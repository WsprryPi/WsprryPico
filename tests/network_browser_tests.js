'use strict';
// Behavioral tests for the shipped browser script; no real browser, network or RF.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const currentCapabilities=JSON.parse(fs.readFileSync(__dirname+'/fixtures/control-capabilities.json','utf8')).capabilities;
const capabilityKeys=JSON.parse(fs.readFileSync(__dirname+'/../engineering/protocol/control-1.schema.json','utf8')).$defs.capabilities.required;
const scripts = process.env.WSPRRY_PICO_BROWSER_SHIPPED ? ['device-presentation.min.js','config-validation.min.js','app.min.js'] : ['locked-controls.js','submission.js','operations.js','device-presentation.js','saved-progress.js','config-validation.js','utc-datetime.js','message-schedule.js','app.js'];
const source = scripts.map(name=>fs.readFileSync(__dirname + '/../src/network/web/'+name,'utf8')).join('\n');
async function fixture(activeConnections = true, configured = true, localMode = false, consumerMode = false, receipt = '', organizationMode = false, options = {}) {
    const ids = ['device-name','device-name-state','device-id','device-boot','apply-engineering-station-progress','apply-engineering-network-progress','save-engineering-network-progress','progress-engineering-station-status','progress-engineering-network-status','apply-progress','apply-station-progress','save-station-progress','save-engineering-station-progress','progress-settings-status','progress-station-status','settings-save-help','station-area','wifi-host-area','station-link','wifi-host-link','initial-config','engineering-station-form','engineering-station-settings','engineering-network-form','engineering-network-settings','hostname-review','hostname-form','hostname-settings','hostname-input','hostname-help','hostname-status','hostname-save','hostname-default','restart-status','restart-cancel','hostname-continue','saved-active-status','saved-readback-details','save-config','save-reconcile-status','saved-readback','read-saved','review-saved','login-recovery','inspect-logins','retire-login','retirement-target','retirement-status','retirement-password','local-logout','local-password-label','local-heading','local-description','consumer-identity-help','notice','local-access','local-login','local-password','local-status','restart','refresh','config','settings','wifi-off','job-settings','state','output','clock','owner','network','discovery-help','recovery','job','job-result','message-settings','message-form','message-text','message-mode','message-frequency','message-shift','message-dot','message-repeats','message-gap','message-dash','message-intra','message-character','message-word','message-preview','message-minute','message-second','job-progress','pin-settings','unused-i2c-choices'];
    ids.push('hostname-link-panel','hostname-link-url','hostname-link-state','hostname-copy','hostname-copy-status');
    ids.push('setup-result-reveal','settings-recovery-access','network-save-result','station-save-result','consumer-save-recovery','setup-recovery-access','amplifier-pin-settings','radio-result-reveal','radio-pins','save-pins','pins-status','station-settings-lock','wifi-settings-lock');
    ids.push('access-toggle','access-state','access-shackle','access-close','login-submit','recovery-reveal','top','status-heading','section-menu','station-identity','radio-settings','time-calibration','advanced-scheduling','message-section','wifi-settings','pico-password-section','hostname-section','connection-section','saved-settings','device-diagnostics');
    ids.push('udp-logging-section','udp-logging-controls','console-frequency-label','console-state','console-warning','console-announcement','console-mode','console-frequency','console-message','console-progress','console-next','console-next-item','console-correction','console-reset','console-actions');
    ids.push('field-access','field-access-form','field-access-settings','field-access-enabled','field-access-read','field-access-status','browser-time-status','pico-password-form','pico-password-settings','pico-password-default','pico-password-status','pico-password-help','pico-password-error','pico-new-password','pico-confirm-password','draft-comparison','message-availability','jump-identity','jump-settings','jump-message','engineering-identity-heading','consumer-identity-heading','radio-settings-heading','job-heading','hostname-error');
    ids.push('wifi-advanced','device-recovery','device-reset-status','device-reset-actions','device-reset-heading','device-reset-provisioning','device-reset-full','device-reset-confirm','device-reset-operation','device-reset-consequences','device-reset-form','device-reset-one','device-reset-two','device-reset-phrase','device-reset-phrase-label','device-reset-execute','device-reset-cancel');
    ids.push('message-frequency-label','message-frequency-help','message-shift-help','message-result');
    ids.push('schedule-save-help','standalone-status','save-beacon-policy','automatic-beacon-settings');
    ids.push('signal-select','signal-editor','signal-selection','cw-switch','wspr-switch','wspr-editor');
    ids.push('cw-enabled','native-stop','native-stop-read','native-stop-status');
    ids.push('public-status-note','message-duration','message-scheduling','message-recurrence','message-interval','message-next','message-submit','message-schedule-controls','message-schedule-status','message-schedule-read','message-schedule-adopt','message-schedule-pause','message-schedule-help');
    const elements = Object.fromEntries(ids.map(id => [id,{disabled:false,value:'',textContent:'',classList:{toggle(){}},files:[]}]));
    elements['message-interval'].value='10';elements['message-minute'].value='0';elements['message-second'].value='5';
    elements['message-mode'].value='qrss'; // Native select initially selects its first option.
    for (const id of ['consumer-setup','consumer-network-settings','consumer-station-settings',
      'consumer-check-save','consumer-network-form','consumer-station-form','consumer-ssid',
      'consumer-password','consumer-time-server','consumer-callsign','consumer-locator','consumer-return','consumer-save-status','consumer-resume'])
      elements[id] = {disabled:false,value:'',textContent:''};
    elements.config.elements = Object.fromEntries(['callsign','locator','power_dbm','ssid','password','ntp_ipv4','enabled','schedules','expiry'].map(id => [id,{value:'',checked:false}]));
    class Option { constructor(text,value) { this.text = text; this.value = String(value); this.disabled = false; } }
    class Select {
        constructor() { this.options = []; this.current = ''; }
        set value(value) { this.current = String(value); }
        get value() { return this.options.some(o=>o.value === this.current) ? this.current : ''; }
        get selectedOptions() { return this.options.filter(o=>o.value===this.value); }
        replaceChildren(...options) { this.options = options; this.current = options[0]?.value || ''; }
        addEventListener(type,callback) { this['on'+type] = callback; }
        querySelector(selector) {const match=selector.match(/^\[value="([^"]+)"\]$/);return match ? this.options.find(o=>o.value===match[1]) : null;}
    }
    for (const key of ['rf_engine','rf_gp','button_gp','amplifier_gp','amplifier_active_high','indicator','indicator_gp','indicator_active_high']) elements.config.elements[key] = new Select();
    elements.config.elements.rf_engine.replaceChildren(new Option('Direct GPIO / PIO','direct'),new Option('Si5351','i2c'));
    elements['consumer-power'] = new Select();
    elements['retirement-target'] = new Select();
    elements.config.elements.indicator.replaceChildren(...['onboard_led','external','disabled'].map(x=>new Option(x,x)));
    elements.config.elements.indicator_active_high.replaceChildren(new Option('Active-high','true'),new Option('Active-low','false'));
    elements.config.elements.amplifier_active_high.replaceChildren(new Option('Active-high','true'),new Option('Active-low','false'));
    const makeNode = tag => ({tag,children:[],ownText:'',attributes:{},classList:{toggle(){},add(){},remove(){}},addEventListener(){},
      get textContent(){return this.ownText+this.children.map(n=>typeof n==='string'?n:n.textContent).join(' ');},
      set textContent(value){this.ownText=String(value);this.children=[];},
      append(...nodes){this.children.push(...nodes);},replaceChildren(...nodes){this.ownText='';this.children=nodes;},
      setAttribute(key,value){this.attributes[key]=value;},getAttribute(key){return this.attributes[key]||null;}});
    elements['draft-comparison']=makeNode('div');
    elements['udp-logging-controls']=makeNode('div');
    const config = {gpio_drive_ma:4,enabled:false,station:{callsign:'AA0NT',locator:'EM18',power_dbm:37},wifi:{ssid:'test',password:null,ntp_ipv4:'192.0.2.1'},schedules:[{period_s:120,phase_s:0}],expires_utc_s:0};
    const state = {job:{boot_id:'a'.repeat(32),state:'empty',owner_id:null,output_active:false,job_id:null},standalone:{reboot_required:false,storage_healthy:true,uncertainty_ns:'1000',clock_state:'synchronized',engine:'test'},network:{enabled:true,link_status:3,ipv4:'127.0.0.1',configured_hostname:'old.local'}};
    elements['config-password'] = elements.config.elements.password;
    elements['local-password-label'].textContent = 'Local-access password';
    for (const id of ['local-password','config-password','consumer-password','retirement-password','pico-new-password','pico-confirm-password']) {
        Object.assign(elements[id], {type:'password',selectionStart:0,selectionEnd:0,selectionDirection:'none',
            setSelectionRange(start,end,direction) { this.selectionStart=start;this.selectionEnd=end;this.selectionDirection=direction; }});
        elements[id+'-toggle'] = {attributes:{},setAttribute(name,value) { this.attributes[name]=value; }};
        elements[id+'-slash'] = {attributes:{hidden:true},toggleAttribute(name,value) { this.attributes[name]=value; }};
    }
    for (const e of Object.values(elements)) if (!e.addEventListener) e.addEventListener = function(type,callback) { (this.listeners ||= {})[type] = callback; };
    for (const [id,e] of Object.entries(elements)) {
      if (!e.focus) e.focus=()=>{elements.focused=id;};
      e.scrollIntoView ||= ()=>{};
    }
    for (const e of [...Object.values(elements),...Object.values(elements.config.elements)]) {
      e.attributes ||= {};e.setAttribute ||= function(k,v){this.attributes[k]=v;};
      e.getAttribute ||= function(k){return this.attributes[k]||null;};
      e.removeAttribute ||= function(k){delete this.attributes[k];delete this[k];};
    }
    elements['local-access'].showModal=function(){this.open=true;};
    elements['local-access'].close=function(){this.open=false;};
    elements['udp-logging-section'].querySelector=()=>null;
    elements['udp-logging-controls'].querySelectorAll=()=>[];
    const navigationLinks=[];
    for(const [id,area] of [['station-identity','station'],['radio-settings','station'],['wspr-editor','station'],['radio-pins','station'],['time-calibration','station'],['advanced-scheduling','station'],['message-section','station'],['field-access','wifi-host'],['wifi-settings','wifi-host'],['pico-password-section','wifi-host'],['hostname-section','wifi-host'],['connection-section','wifi-host'],['wifi-advanced','wifi-host'],['saved-settings',null],['device-diagnostics',null]]) {
      const e=elements[id];e.tagName='DETAILS';e.open=false;e.contains=()=>false;e.querySelectorAll=()=>[];
      e.parentElement=area ? elements[area==='station'?'station-area':'wifi-host-area'] : null;
      e.querySelector=()=>({focus:()=>{elements.focused=id+'-summary';}});
      e.closest=()=>e.parentElement;
      if(e.parentElement)e.parentElement.getAttribute=()=>area;
      navigationLinks.push({getAttribute:()=> (area?'/'+area:'')+'#'+id,addEventListener(type,callback){this[type]=callback;}});
    }
    const calls = [];
    let sequence = 0;
    const f = {elements,state,calls,config,confirm:true,failConfig:false,offline:false,localMode,mappedSession:'d'.repeat(32),restartMode:'success',now:Date.now(),maximumDuration:'3600000000000',maximumEvents:512,scheduleSupport:true,nativeStopSupport:true,...options};
    class TestDate extends Date { static now() { return f.now; } }
    elements['station-link'].getAttribute=()=>'/station';
    elements['wifi-host-link'].getAttribute=()=>'/wifi-host';
    for(const id of ['station-link','wifi-host-link']) elements[id].setAttribute=function(name,value){this[name]=value;};
    for(const input of Object.values(elements.config.elements)) input.reportValidity=()=>true;
    for(const [id,names] of [['engineering-station-form',['callsign','locator','power_dbm']],['engineering-network-form',['ssid','password','ntp_ipv4']],['config',['schedules','expiry']]])
      elements[id].querySelectorAll=()=>names.map(name=>elements.config.elements[name]);
    const context = vm.createContext({Option,URL,URLSearchParams,document:{documentElement:makeNode("html"),querySelector:()=>null,getElementById:id=>elements[id],createElement:makeNode,addEventListener(){},querySelectorAll:selector=>selector==='a[href]' ? [elements['station-link'],elements['wifi-host-link'],...navigationLinks] : ['.field-result','[aria-invalid]','#udp-logging-controls summary, #gps-settings summary'].includes(selector)?[]:[elements['station-link'],elements['wifi-host-link']]},crypto:{randomUUID:()=> (++sequence).toString(16).padStart(32,'0')},AbortSignal,Date:TestDate,clearTimeout,setTimeout:fn=>{f.now+=2000;fn();},JSON,BigInt,Number,Error,confirm:()=>{if(f.confirmAdvance)f.now+=f.confirmAdvance;return f.confirm;},
        fetch:async (path, options) => {
            calls.push({path,options});
            if(f.expireResetRead&&path.endsWith('config')&&options.method==='GET'){f.expireResetRead=false;f.now+=16000;vm.runInContext('consoleTick()',context);}
            if (f.offline) throw new Error('offline');
            let data, status = 200;
            if (path === '/local/v1/identity' && f.localDiscoveryFailure) throw new Error('synthetic discovery timeout');
            if (['/local/v1/logout','/local/v1/login'].includes(path)) data={ok:true};
            else if (path === '/local/v1/identity') { status = f.localMode ? 200 : 404; data = f.localMode ? {device_id:'1'.repeat(32),surface:'normal'} : {error:{code:'not_found'}}; }
            else if (path === '/local/v1/status') data = {control_session:f.mappedSession};
            else if (path.endsWith('hostname')) {
                if (options.method === 'PUT') { f.savedHostname=JSON.parse(options.body).hostname; f.hostnameGeneration=(f.hostnameGeneration||1)+1; }
                data = {schema:'hostname',target:{scope:'member',device_id:f.hostnameDevice||'1'.repeat(32),boot_id:state.job.boot_id},
                    saved:f.savedHostname||state.network.configured_hostname,active:state.network.configured_hostname,default:'default.local',writable:true,pending_restart:!!f.savedHostname&&f.savedHostname!==state.network.configured_hostname,reason:'',generation:String(f.hostnameGeneration||1),storage_healthy:true};
            }
            else if (path.endsWith('hardware')) data={schema:'hardware',target:{scope:'member',device_id:'1'.repeat(32),boot_id:state.job.boot_id},saved:config.pins||null,saved_generation:'1',active:null,active_revision:null,pending_restart:false,application_error:null,execution_engine:'simulated',storage_healthy:true};
            else if (path.endsWith('message-schedule')||path.endsWith('message-schedule/pause')) {
                if (options.method==='GET' && f.scheduleReadFailure) throw new Error('schedule read unavailable');
                if (options.method==='PUT') {
                    const {draft,schedule,select}=JSON.parse(options.body);
                    if (select) {
                        (f.selections??=[]).push(select);
                        f.savedMessageSchedule=null;
                    } else if (draft) {
                        assert.equal(draft.enabled,false);
                        (f.drafts??={})[draft.message.mode]=draft;
                    } else {
                        f.scheduleSaves=(f.scheduleSaves||0)+1;
                        f.savedMessageSchedule=schedule;
                    }
                    if (f.loseScheduleSave) throw new Error('reply lost after save');
                }
                if (path.endsWith('/pause')) {
                    if(f.savedMessageSchedule && !f.schedulePausePending)f.savedMessageSchedule.enabled=false;
                    if(f.loseSchedulePause)throw new Error('reply lost after pause');
                }
                data={schema:'message-schedule',preparation_lead_ns:'2000000000',target:{scope:'member',device_id:'1'.repeat(32),boot_id:state.job.boot_id},saved:f.savedMessageSchedule||null,selection:{mode:f.savedMessageSchedule?.message.mode||'wspr',enabled:!!f.savedMessageSchedule?.enabled,wspr_applied:true},drafts:{qrss:null,fskcw:null,dfcw:null,...f.drafts},profiles:{qrss:null,fskcw:null,dfcw:null},writable:true,state:f.scheduleState||(f.savedMessageSchedule?(f.savedMessageSchedule.enabled?'waiting':'paused'):'not_configured'),pause_pending:!!f.schedulePausePending,next_start_utc_ns:null,last_start_utc_ns:null,last_job_id:null,last_result:null,last_error:null};
            }
            else if (path.endsWith('pins')) data = {choices:{eligible_gps:[...Array(23).keys(),26,27,28],i2c_pairs:[{controller:0,sda_gp:4,scl_gp:5}]}};
            else if (path.endsWith('application')) data = f.appV2 || {
                schema:'application',target:{scope:'member',device_id:'1'.repeat(32),boot_id:state.job.boot_id},
                station:{saved:structuredClone(config.station)},hardware:f.appHardware || {saved:config.pins || null,active:null,pending_restart:true,application_error:null},
                recurrence:{},capabilities:{station_encoding:'wspr_type123_auto'},reboot_required:false,wspr_plan:null};
            else if (path.endsWith('wspr-plan')) data={schema:'wspr-plan',supported:true,frame_types:['type1'],frames:1,slot_separation_s:120,rationale:'Type 1',type2_ambiguous:false,alternate_callsign:null};
            else if (path.endsWith('capabilities')) data = {...Object.fromEntries(capabilityKeys.map(key=>[key,structuredClone(currentCapabilities[key])])),...(f.operations?{operations_status:structuredClone(currentCapabilities.operations_status)}:{}),...(f.scheduleSupport?{message_schedule:{schema:'message-schedule',path:'/api/control/v1/message-schedule',pause:'/api/control/v1/message-schedule/pause',min_repeat_minutes:1,max_repeat_minutes:307445734,preparation_lead_ns:'2000000000',max_storage_bytes:1984}}:{}),configuration_updates:{schema:'config-update',path:'/api/control/v1/config/update',method:'POST',modes:['merge'],max_update_bytes:2048,max_config_bytes:4096},features:{...currentCapabilities.features,restart:true},active_execution_connections:activeConnections,message_limits:{...currentCapabilities.message_limits,max_characters:32},execution:{...structuredClone(currentCapabilities.execution),maximum_arm_uncertainty_ns:'1000000',max_job_duration_ns:f.maximumDuration,max_events:f.maximumEvents}};
            else if (path.endsWith('restart')) {
                if (f.restartMode === 'lost') throw new Error('lost restart response');
                if (f.restartMode === 'success') { state.job.boot_id = 'b'.repeat(32); if(f.operations) f.operations.target.boot_id=f.operations.job.boot_id=f.operations.standalone.boot_id=state.job.boot_id; }
                status = 202; data = {restart_requested:true};
            } else if (path.endsWith('consumer/password')) data = {schema:'pico-password',target:{scope:'member',device_id:'1'.repeat(32),boot_id:'a'.repeat(32)},wifi_default:true,saved:true};
            else if(path.endsWith('schedules/stop')) {
                if(options.method==='POST') {
                    const body=JSON.parse(options.body);
                    assert.equal(body.schema,'schedule-stop');assert.equal(body.stop,true);
                    assert.equal(body.target.boot_id,state.job.boot_id);
                    f.nativeStopWrites=(f.nativeStopWrites||0)+1;
                    config.enabled=false;if(f.savedMessageSchedule)f.savedMessageSchedule.enabled=false;
                    state.job.state='aborted';state.job.owner_id=null;state.job.output_active=false;
                    f.nativeStopped=true;f.savedRevision='"native-stop-'+f.nativeStopWrites+'"';
                    if(f.nativeStopLost)throw Error('lost native stop response');
                }
                data={schema:'schedule-stop',target:{scope:'member',device_id:'1'.repeat(32),boot_id:state.job.boot_id},
                    wspr_enabled:config.enabled,message_enabled:!!f.savedMessageSchedule?.enabled,owned:state.job.owner_id!==null,
                    output_active:state.job.output_active,stopped:!!f.nativeStopped};
                if(f.nativeStopWrongTarget)data.target.device_id='2'.repeat(32);
            }
            else if(path.endsWith('operations')) { if(f.delayObservation) await f.delayObservation; data=structuredClone(f.operations); }
            else if (path.endsWith('status')) data = structuredClone(state);
            else if (path.endsWith('config/update')) {
                if(f.configSaveMode==='before') throw new Error('lost before dispatch');
                const patch=JSON.parse(options.body).config;
                f.configCommits=(f.configCommits||0)+1;
                for(const [key,value] of Object.entries(patch)) if(!['station','wifi'].includes(key)) config[key]=structuredClone(value);
                if(patch.station)Object.assign(config.station,patch.station);
                if(patch.wifi)Object.assign(config.wifi,patch.wifi,{password:null});
                if(f.configSaveMode==='lost') throw new Error('lost after commit');
                if(f.failConfig){status=412;data={error:{code:'revision_conflict'}};}
                else data={config:structuredClone(config)};
            }
            else if (path.endsWith('config')) {
                if (options.method === 'PUT' && f.configSaveMode) {
                    if (f.configSaveMode === 'before') throw new Error('lost before dispatch');
                    f.configCommits=(f.configCommits||0)+1;Object.assign(config,JSON.parse(options.body));
                    if (f.configSaveMode === 'lost') throw new Error('lost after commit');
                }
                if (options.method === 'PUT' && f.failConfig) { status = 412; data = {error:{code:'revision_conflict'}}; }
                else data = {config:configured || options.method === 'PUT' ? structuredClone(config) : null};
            } else throw new Error('Unexpected request ' + path);
            if(path==='/api/control/v1/capabilities'&&f.nativeStopSupport)
                data.schedule_stop=JSON.parse(fs.readFileSync(__dirname+'/../engineering/protocol/control-1.schema.json')).resource_descriptors.schedule_stop;
            return {status,ok:status>=200&&status<300,json:async()=>{if(path.endsWith('config/update') && options.method==='POST'){if(f.configSaveMode==='json')throw new Error('lost body');if(f.configSaveMode==='empty')return {};if(f.configSaveMode==='wrong')return {config:'wrong'};if(f.configSaveMode==='expiry')return {config:{...data.config,expires_utc_s:'bad'}};if(f.configSaveMode==='pins')return {config:{...data.config,pins:{...data.config.pins,indicator:{}}}};if(f.configSaveMode==='null')return {config:null};}return path.startsWith('/api/control/v1/') ? {contract:'Wsprry-Control/1',...data} : data;},headers:{get:()=> f.savedRevision || '"original-revision"'}};
        }});
    f.events = {}; context.addEventListener=(name,handler)=>{f.events[name]=handler;};
    context.location={href:'http://127.0.0.1/',hash:receipt,pathname:'/',search:''};
    context.history={state:null,replaceState:(value,__,url)=>{context.history.state=value;context.location.hash=url.includes('#')?url.slice(url.indexOf('#')):'';}};
    if (consumerMode) {
        f.radio = {
            authenticated:false,
            publicRead:async(path)=>{
                f.publicReads=(f.publicReads||0)+1;
                if(f.publicStatusFailure) throw Error('status unavailable');
                return context.fetch('/api/control/v1/'+path,{method:'GET'});
            },
            publicStatus:async()=>{
                f.publicReads=(f.publicReads||0)+1;
                if (f.publicStatusFailure) throw Error('status unavailable');
                return {schema:'public-status',device_id:'1'.repeat(32),boot_id:state.job.boot_id,state:state.job.state,output_active:state.job.output_active,owned:state.job.owner_id!==null,clock_state:state.standalone.clock_state,utc_now_ns:state.standalone.utc_now_ns||String(BigInt(f.now)*1000000n),uncertainty_ns:state.standalone.uncertainty_ns,engine:state.standalone.engine};
            },
            identity:async()=>({device_id:'1'.repeat(32),boot_id:'a'.repeat(32),generation:'3'}),
            login:async()=>{ f.radio.authenticated=true; },
            readPolicy:async()=>{ f.policyReads=(f.policyReads||0)+1; },
            request:async(path,method='GET',body)=>{
                if (!f.radio.authenticated) throw new Error('Log in again');
                return context.fetch('/api/control/v1/'+path,{method,body:body===undefined?undefined:JSON.stringify(body)});
            },
            prepareNetwork:async()=>({kind:'network',device:'1'.repeat(32),generation:'4',digest:'a'.repeat(64),submit:{secret:'must-not-survive'}}),
            submitSetup:async()=>{ f.setupSubmits=(f.setupSubmits||0)+1; f.radio.authenticated=false; throw new Error('reply lost'); },
            checkSetup:async()=> f.setupCheckResult || 'saved',
            clear:()=>{ f.radio.authenticated=false; },logout:async()=>{ f.radio.authenticated=false; }
        };
        context.WsprryPicoConsumerRadio={createClient:()=>f.radio};
    }
    f.links=navigationLinks;
    context.history.pushState=(value,__,url)=>{context.history.state=value;context.location.pathname=url.split('#')[0];context.location.hash=url.includes('#')?url.slice(url.indexOf('#')):'';};
    vm.runInContext(fs.readFileSync(__dirname+'/../src/network/web/control-contract.js','utf8'),context);
    vm.runInContext(fs.readFileSync(__dirname+'/../src/network/web/udp-logging.js','utf8'),context);
    vm.runInContext(source,context);
    await new Promise(setImmediate);
    if(organizationMode)vm.runInContext(fs.readFileSync(__dirname+'/../src/network/web/'+(process.env.WSPRRY_PICO_BROWSER_SHIPPED?'organization.min.js':'organization.js'),'utf8'),context);
    f.context = context;
    f.form = elements.config.elements;
    f.configReads = () => calls.filter(c=>c.path.endsWith('config') && c.options.method==='GET').length;
    f.prepareMessage = (mode='qrss',text='E') => {
        const values = {text,mode,frequency:'135500',shift:'5',dot:'3',repeats:'1',gap:'1',dash:'3',intra:'1',character:'3',word:'7',minute:'0',second:'5'};
        for (const [key,value] of Object.entries(values)) elements['message-'+key].value=value;
    };
    return f;
}
module.exports={fixture};
if (require.main === module) (async () => {
    const profile=await fixture(), editor=profile.elements;
    profile.scheduleSupport=true;
    vm.runInContext('capabilities=null',profile.context);
    await editor.refresh.onclick();
    profile.prepareMessage('qrss','E');
    await editor['message-form'].onsubmit({preventDefault(){}});
    assert.equal(profile.savedMessageSchedule.enabled,false);
    assert(vm.runInContext(`(()=>{
        const current=messageScheduleReadback.data;
        const valid=value=>WsprryMessageSchedule.valid(value);
        const error={code:'INTERNAL_ERROR',message:'test',retryable:false};
        return valid(current) && !valid({...current,preparation_lead_ns:undefined}) &&
          valid({...current,last_error:{...error,detail:{stage:'prepare'}}}) &&
          !valid({...current,last_error:{...error,detail:{unknown:true}}});
    })()`,profile.context));
    const modulation=editor['message-mode'];
    function choose(mode) {
        modulation.value=mode;
        editor['message-form'].oninput({target:modulation});
        modulation.onchange();
    }
    choose('fskcw');
    const pendingTimers=new Map(), originalTimer=profile.context.setTimeout;
    profile.context.setTimeout=(fn,delay)=>{
        if (delay!==800) return originalTimer(fn,delay);
        pendingTimers.set(1,fn);
        return 1;
    };
    profile.context.clearTimeout=id=>pendingTimers.delete(id);
    editor['message-text'].value='KEEP';
    editor['message-form'].oninput({target:editor['message-text']});
    const snapshotDraft=()=>vm.runInContext('[messageDraftState(),messageEdited,messageBaseline,cwDraftTimer]',profile.context);
    const beforeCancel=snapshotDraft(), preview=editor['message-preview'].textContent;
    profile.drafts={qrss:profile.savedMessageSchedule};
    await editor.refresh.onclick();
    profile.context.confirm=()=>false;
    choose('qrss');
    assert.equal(modulation.value,'fskcw');
    assert.deepEqual(snapshotDraft(),beforeCancel);
    assert.equal(pendingTimers.size,1,'Cancel retains the pending FSKCW autosave');
    assert.equal(editor['message-preview'].textContent,preview);
    profile.context.confirm=()=>true;
    choose('qrss');
    assert.equal(modulation.value,'qrss');
    assert.equal(editor['message-text'].value,'E');
    assert.equal(pendingTimers.size,0,'Accept discards the previous autosave');
    editor['signal-editor'].value='wspr';
    async function selectDuringRead() {
        const poll=vm.runInContext('action(()=>readMessageSchedule(),{background:true})',profile.context);
        assert.equal(editor['signal-select'].disabled,false);
        await Promise.all([poll,editor['signal-select'].onclick()]);
    }
    profile.drafts={};
    await selectDuringRead();
    assert.equal(profile.selections,undefined);
    assert.match(editor.notice.textContent,/Selection cancelled/);
    await selectDuringRead();
    assert.deepEqual(profile.selections,[{mode:'wspr',stop:false}]);
    assert.equal(editor['signal-selection'].textContent,'Selected: WSPR');

    const recurrence=await fixture();recurrence.scheduleSupport=true;
    vm.runInContext('capabilities=null',recurrence.context);await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-schedule-controls'].hidden,false,'native recurring message controls remain available');
    recurrence.prepareMessage('qrss','CQ CQ DE AA0NT EM18 QRSS TEST 73');recurrence.elements['message-interval'].value='20';
    recurrence.elements['message-form'].oninput();
    assert.equal(recurrence.elements['message-schedule-controls'].hidden,false);
    assert.equal(recurrence.elements['message-schedule-read'].hidden,true);
    assert.equal(recurrence.elements['message-schedule-adopt'].hidden,true);
    assert.equal(recurrence.elements['message-schedule-pause'].hidden,true);
    await recurrence.elements['message-form'].onsubmit({preventDefault(){}});
    assert.equal(recurrence.savedMessageSchedule.enabled,false);
    recurrence.elements['cw-enabled'].checked=true;
    await recurrence.elements['cw-enabled'].onchange();
    assert.equal(recurrence.savedMessageSchedule.enabled,true);
    assert.equal(recurrence.scheduleSaves,2);assert.equal(recurrence.savedMessageSchedule.repeat_minutes,20);
    assert.equal(recurrence.calls.filter(c=>c.path.endsWith('jobs')).length,0);
    assert.equal(recurrence.elements['message-schedule-pause'].hidden,true,'ordinary disable uses the status switch');
    recurrence.elements['message-text'].value='UNSAVED';
    recurrence.elements['message-form'].oninput();await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-text'].value,'UNSAVED');
    assert.equal(recurrence.elements['message-schedule-controls'].hidden,false,'refresh preserves access to the saved schedule');
    assert.equal(recurrence.elements['message-schedule-adopt'].hidden,false);
    const beforeRestore=recurrence.calls.length;
    recurrence.context.confirm=()=>false;recurrence.elements['message-schedule-adopt'].onclick();
    assert.equal(recurrence.elements['message-text'].value,'UNSAVED');
    recurrence.context.confirm=()=>true;
    recurrence.elements['message-schedule-adopt'].onclick();assert.equal(recurrence.elements['message-text'].value,'CQ CQ DE AA0NT EM18 QRSS TEST 73');
    assert.equal(recurrence.calls.length,beforeRestore,'restore changes the editor without network requests');
    recurrence.loseScheduleSave=true;await recurrence.elements['message-form'].onsubmit({preventDefault(){}});
    assert.equal(recurrence.scheduleSaves,3);
    await recurrence.elements['message-form'].onsubmit({preventDefault(){}});assert.equal(recurrence.scheduleSaves,3);
    assert.match(recurrence.elements['message-schedule-status'].textContent,/unconfirmed/);
    await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-schedule-read'].hidden,false);
    assert.equal(recurrence.elements['message-schedule-adopt'].hidden,true);
    assert.equal(recurrence.elements['message-submit'].disabled,true,'ordinary refresh does not clear recovery');
    recurrence.loseScheduleSave=false;await recurrence.elements['message-schedule-read'].onclick();
    assert.equal(recurrence.elements['message-schedule-read'].hidden,true);
    assert.equal(recurrence.elements['message-result'].textContent,'','confirmed read clears the resolved save error');
    recurrence.schedulePausePending=true;recurrence.scheduleState='pausing';
    await recurrence.elements['message-schedule-pause'].onclick();
    assert.equal(recurrence.elements['message-schedule-pause'].hidden,true,'pending pause cannot be repeated');
    assert.match(recurrence.elements['message-schedule-status'].textContent,/Keep the Pico powered/);
    recurrence.schedulePausePending=false;recurrence.scheduleState=null;recurrence.savedMessageSchedule.enabled=false;
    await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-schedule-pause'].hidden,true,'already paused action is omitted');
    assert.equal(recurrence.elements['message-schedule-help'].hidden,true);
    assert.match(recurrence.elements['message-schedule-status'].textContent,/Transmit Enabled/);
    recurrence.scheduleState='recovery_required';await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-schedule-pause'].hidden,false,'recovery is actionable even for a disabled saved schedule');
    assert.equal(recurrence.elements['message-schedule-pause'].textContent,'Acknowledge interrupted schedule');
    recurrence.scheduleState=null;recurrence.loseSchedulePause=true;
    await recurrence.elements['message-schedule-pause'].onclick();
    assert.equal(recurrence.elements['message-schedule-read'].hidden,false);
    await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-submit'].disabled,true,'lost pause needs explicit readback');
    recurrence.loseSchedulePause=false;await recurrence.elements['message-schedule-read'].onclick();
    recurrence.scheduleReadFailure=true;await recurrence.elements.refresh.onclick();
    assert.equal(recurrence.elements['message-schedule-controls'].hidden,false);
    assert.equal(recurrence.elements['message-schedule-read'].hidden,false,'failed reads retain a recovery action');
    recurrence.scheduleReadFailure=false;await recurrence.elements['message-schedule-read'].onclick();
    assert.equal(recurrence.elements['message-schedule-read'].hidden,true);
    const publicPage=await fixture(true,true,false,true);
    assert.equal(publicPage.elements.focused,undefined);
    publicPage.elements['access-toggle'].onclick();assert.equal(publicPage.elements.focused,'local-password');assert.equal(publicPage.elements['local-access'].open,true);publicPage.elements['access-close'].onclick();
    assert(publicPage.publicReads>1);
    assert.equal(publicPage.form.callsign.value,'AA0NT');
    assert.equal(publicPage.elements['station-settings-lock'].disabled,true);
    assert.equal(publicPage.elements['wifi-settings-lock'].disabled,true);
    assert(publicPage.calls.every(c=>!c.path.startsWith('/api/control/v1/') || c.options.method==='GET'));
    assert.equal(publicPage.elements.state.textContent,'empty');
    assert.equal(publicPage.elements.output.textContent,'Inactive');
    assert.equal(publicPage.elements['message-settings'].disabled,true);
    publicPage.elements['local-password'].value='unsent draft';
    publicPage.elements.focused='message-text';
    publicPage.state.job.state='running';publicPage.state.job.output_active=true;
    await publicPage.elements.refresh.onclick();
    assert.equal(publicPage.elements.state.textContent,'running');
    assert.equal(publicPage.elements.output.textContent,'Active');
    assert.equal(publicPage.elements.focused,'message-text');
    assert.equal(publicPage.elements['local-password'].value,'unsent draft');
    publicPage.publicStatusFailure=true;await publicPage.elements.refresh.onclick();
    assert.equal(publicPage.elements.output.textContent,'Unknown');
    assert.equal(publicPage.elements['public-status-note'].hidden,true);
    publicPage.publicStatusFailure=false;await publicPage.elements.refresh.onclick();
    assert.equal(publicPage.elements.output.textContent,'Active');
    const durationPage=await fixture();
    for (const mode of ['qrss','fskcw','dfcw']) {
      durationPage.prepareMessage(mode,'CQ CQ DE AA0NT EM18 QRSS TEST 73');
      durationPage.elements['message-frequency'].value='';
      durationPage.elements['message-form'].oninput();
      assert.match(durationPage.elements['message-duration'].textContent,mode==='dfcw' ? /11 min 9.000001 s/ : /15 min 3.000001 s/);
      durationPage.elements['message-repeats'].value='2';durationPage.elements['message-gap'].value='10';
      durationPage.elements['message-form'].oninput();
      assert.match(durationPage.elements['message-duration'].textContent,mode==='dfcw' ? /22 min 28.000001 s/ : /30 min 16.000001 s/);
    }
    durationPage.elements['message-text'].value='unsupported!';durationPage.elements['message-form'].oninput();
    assert.match(durationPage.elements['message-duration'].textContent,/unavailable.*Unsupported character/);
    assert.equal(durationPage.calls.filter(c=>c.path.endsWith('jobs')).length,0);
    const organized=await fixture(true,true,false,false,'',true);
    const submit={preventDefault(){}};
    organized.form=organized.elements.config.elements;
    organized.form.schedules.value='invalid unrelated schedule';
    organized.form.callsign.value='K1ABC';
    organized.form.callsign.reportValidity=()=>false;
    await organized.elements['engineering-station-form'].onsubmit(submit);
    assert.equal(organized.calls.filter(c=>c.path.endsWith('config/update')).length,0);
    organized.form.callsign.reportValidity=()=>true;
    await organized.elements['engineering-station-form'].onsubmit(submit);
    assert.equal(organized.config.station.callsign,'K1ABC');
    assert.equal(organized.form.schedules.value,'invalid unrelated schedule');
    organized.form.password.value='private-test-password';
    await organized.elements['engineering-network-form'].onsubmit(submit);
    assert.equal(vm.runInContext('saveAttempt.intended.config.wifi.password',organized.context),null);
    assert.equal(organized.form.password.value,'');
    assert.equal(organized.calls.filter(c=>c.path.endsWith('jobs')).length,0);
    organized.context.location.pathname='/wifi-host';organized.context.location.hash='#hostname-form';
    const click={button:0,preventDefault(){}};
    organized.elements['station-link'].listeners.click(click);
    assert.equal(organized.elements['station-area'].hidden,false);
    const areaReceipt='#save='+encodeURIComponent(JSON.stringify({kind:'station',device:'1'.repeat(32),generation:'2',digest:'a'.repeat(64)}));
    organized.context.location.hash=areaReceipt;
    organized.elements['wifi-host-link'].listeners.click(click);
    assert.equal(organized.context.location.hash,areaReceipt);
    assert.equal(organized.elements['wifi-host-area'].hidden,false);
    organized.form.callsign.value='UNSAVED';organized.elements['engineering-station-form'].listeners.input();
    await organized.elements.refresh.onclick();
    assert.equal(organized.form.callsign.value,'UNSAVED');
    const jumpReceipt=organized.context.location.hash, jumpRequests=organized.calls.length;
    organized.links.find(link=>link.getAttribute().endsWith('#message-section')).click(click);assert.equal(organized.elements.focused,'message-section-summary');
    assert.equal(organized.context.location.hash,jumpReceipt);assert.equal(organized.calls.length,jumpRequests);
    assert.equal(organized.elements['message-text'].value,'73 DE AA0NT');
    organized.elements['message-text'].value='';
    organized.elements['message-form'].oninput();
    assert.match(organized.elements['message-preview'].textContent,/message has 0/);
    const compact=await fixture();
    compact.context.progressSnapshot={fields:{},station:compact.config.station};
    vm.runInContext('savedReadback={config:currentConfig,progress:progressSnapshot};showDraftComparison()',compact.context);
    assert.ok(!compact.elements['draft-comparison'].textContent.includes('Time server'));
    assert.ok(!compact.elements['draft-comparison'].textContent.includes('Standalone schedule enabled'));
    vm.runInContext('currentConfig.pins=readPins();savedReadback.config=currentConfig;showDraftComparison()',compact.context);
    assert.ok(!compact.elements['draft-comparison'].textContent.includes('Switch GPIO'));
    assert.ok(!compact.elements['draft-comparison'].textContent.includes('Indicator GPIO'));
    compact.context.progressSnapshot.fields={enabled:null,wifi:null,schedules:[]};
    vm.runInContext('showDraftComparison()',compact.context);
    assert.match(compact.elements['draft-comparison'].textContent,/Cleared \/ unset/);
    assert.match(compact.elements['draft-comparison'].textContent,/Schedules \(interval/);
    compact.state.standalone.reboot_required=true;await compact.elements.refresh.onclick();
    assert.match(compact.elements['message-availability'].textContent,/require a restart/);
    compact.state.standalone.reboot_required=false;compact.state.job.output_active=null;
    await compact.elements.refresh.onclick();assert.match(compact.elements['message-availability'].textContent,/RF output is unknown/);assert.equal(compact.elements.restart.disabled,true);
    const naming=await fixture();
    assert.equal(naming.elements['hostname-input'].value,'old');
    assert.equal(naming.elements['hostname-link-url'].textContent,'http://old.local/');
    const copied=[];
    naming.context.isSecureContext=true;
    naming.context.navigator={clipboard:{writeText:async value=>{copied.push(value);}}};
    const copyCalls=naming.calls.length;
    await naming.elements['hostname-copy'].onclick(submit);
    assert.deepEqual(copied,['http://old.local/']);
    assert.equal(naming.calls.length,copyCalls,'copy is local and sends no request');
    assert.equal(naming.elements['hostname-copy-status'].textContent,'Link copied');
    naming.elements['hostname-input'].value='Pico-New';naming.elements['hostname-input'].listeners.input();
    assert.equal(naming.elements['hostname-link-url'].textContent,'http://pico-new.local/');
    assert.match(naming.elements['hostname-link-state'].textContent,/^Intended/);
    assert.equal(naming.elements['hostname-copy-status'].textContent,'');
    naming.context.location.href='https://secret:password@127.0.0.1:8443/settings?secret=query#private';
    vm.runInContext('renderHostnameLink()',naming.context);
    assert.equal(naming.elements['hostname-link-url'].textContent,'https://pico-new.local:8443/');
    let finishCopy;
    naming.context.navigator.clipboard.writeText=value=>new Promise(resolve=>{copied.push(value);finishCopy=resolve;});
    const pendingCopy=naming.elements['hostname-copy'].onclick(submit);
    assert.equal(naming.elements['hostname-copy'].getAttribute('aria-disabled'),'true');
    await naming.elements['hostname-copy'].onclick(submit);
    assert.equal(copied.length,2,'only one outstanding clipboard write');
    naming.elements['hostname-input'].value='another';naming.elements['hostname-input'].listeners.input();
    finishCopy();await pendingCopy;
    assert.equal(naming.elements['hostname-copy-status'].textContent,'','stale completion cannot confirm a changed link');
    const suspendedCopy=naming.elements['hostname-copy'].onclick(submit);
    naming.events.pagehide();finishCopy();await suspendedCopy;
    assert.equal(naming.elements['hostname-copy-status'].textContent,'');
    assert.equal(naming.elements['hostname-copy'].getAttribute('aria-disabled'),'true');
    naming.events.pageshow();
    naming.context.navigator.clipboard.writeText=async()=>{throw Error('Denied');};
    await naming.elements['hostname-copy'].onclick(submit);
    assert.match(naming.elements['hostname-copy-status'].textContent,/Could not copy automatically/);
    const mismatchedCopy=await fixture();
    // The server fixture is not the browser's delivered observation. Change
    // the observed boot at this boundary without supplying a new hostname read.
    vm.runInContext('snapshot={...snapshot,job:{...snapshot.job,boot_id:"b".repeat(32)}};renderHostnameLink()',mismatchedCopy.context);
    assert.equal(mismatchedCopy.elements['hostname-link-url'].textContent,'','a newly observed boot requires fresh hostname readback');


    const namingWrites=naming.calls.filter(c=>c.options?.method && c.options.method!=='GET').length;
    for(const invalid of ['','x'.repeat(64),'K','bad name','new.local','.new','new.','a.b']) {
        naming.elements['hostname-input'].value=invalid;naming.elements['hostname-input'].listeners.input();
        assert.equal(naming.elements['hostname-link-url'].textContent,'');
        assert.equal(naming.elements['hostname-copy'].getAttribute('aria-disabled'),'true');await naming.elements['hostname-form'].onsubmit(submit);
        assert.equal(naming.elements['hostname-input'].getAttribute('aria-invalid'),'true');
        assert.equal(naming.calls.filter(c=>c.options?.method && c.options.method!=='GET').length,namingWrites,'invalid label sends no mutation');
    }
    naming.elements['hostname-default'].onclick();
    assert.equal(naming.elements['hostname-input'].value,'default');
    assert.equal(naming.elements['hostname-input'].getAttribute('aria-invalid'),'false');
    assert.equal(naming.elements['hostname-error'].textContent,'');
    const initial=await fixture(true,false,false,false,'',true);
    Object.assign(initial.form.callsign,{value:'K1ABC'});initial.form.locator.value='FN42';initial.form.power_dbm.value='30';
    initial.form.ssid.value='first-network';initial.form.password.value='first-password';initial.form.ntp_ipv4.value='pool.ntp.org';
    await initial.elements['initial-config'].onclick();
    assert.equal(initial.calls.filter(c=>c.path.endsWith('config/update')&&c.options.method==='POST').length,1);
    const initialBody=JSON.parse(initial.calls.find(c=>c.path.endsWith('config/update')&&c.options.method==='POST').options.body).config;
    assert.equal(initialBody.station.callsign,'K1ABC');assert.equal(initialBody.wifi.ssid,'first-network');
    const bookmark=await fixture(true,true,false,true,'#hostname-form',true);
    await bookmark.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(bookmark.context.location.hash,'#hostname-form');
    const returning='#'+new URLSearchParams({'hostname-return':JSON.stringify({device:'1'.repeat(32),boot:'a'.repeat(32),name:'new.local'})});
    const pendingReturn=await fixture(true,true,false,true,returning,true);
    await pendingReturn.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(pendingReturn.context.location.hash,returning);
    const hostname = await fixture();
    hostname.context.location.href='http://secret-user:secret-password@127.0.0.1/old?secret=query';
    vm.runInContext('showContinuation({device:"1".repeat(32),boot:"a".repeat(32),name:"pico-a.local"})',hostname.context);
    const continuation=new URL(hostname.elements['hostname-continue'].href);
    assert.equal(continuation.username,'');assert.equal(continuation.password,'');assert.equal(continuation.search,'');
    assert.equal(vm.runInContext('canonicalHostname("K.local")',hostname.context),null);
    assert.equal(vm.runInContext('canonicalHostname("K.LOCAL.")',hostname.context),'k.local');
    hostname.savedHostname='pico-a.local';await hostname.elements.refresh.onclick();
    assert.equal(hostname.elements['hostname-continue'].hidden,false);
    hostname.savedHostname='old.local';await hostname.elements.refresh.onclick();
    assert.equal(hostname.elements['hostname-continue'].hidden,true);assert.equal(hostname.elements['hostname-continue'].href,'');
    const wrongLocalReceipt='#'+new URLSearchParams({'hostname-return':JSON.stringify({device:'2'.repeat(32),boot:'a'.repeat(32),name:'pico-a.local'})});
    const wrongLocal=await fixture(true,true,true,false,wrongLocalReceipt);
    wrongLocal.elements['local-password'].value='test-password';
    await wrongLocal.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(wrongLocal.calls.some(c=>c.path==='/local/v1/login'),false);
    assert.equal(wrongLocal.elements['local-password'].value,'');
    const visibility = await fixture(true,true,false,true);
    const password = visibility.elements['local-password'];
    password.value = 'Correctable 63-char draft: ' + 'x'.repeat(36);
    password.selectionStart=3;password.selectionEnd=11;password.selectionDirection='backward';
    const toggle=visibility.elements['local-password-toggle'], requests=visibility.calls.length;
    toggle.onclick();
    assert.equal(password.type,'text');
    assert.equal(password.value.length,63);
    assert.deepEqual([password.selectionStart,password.selectionEnd,password.selectionDirection],[3,11,'backward']);
    assert.equal(toggle.attributes['aria-label'],'Hide pico password');
    assert.equal(toggle.attributes['aria-pressed'],'true');
    assert.equal(visibility.elements['local-password-slash'].attributes.hidden,false);
    assert.equal(visibility.elements['consumer-password'].type,'password');
    assert.equal(visibility.calls.length,requests); // No login, save or network operation.
    toggle.onclick();
    assert.equal(password.type,'password');assert.equal(password.value.length,63);
    visibility.elements['local-login'].onreset();
    assert.equal(toggle.attributes['aria-pressed'],'false');
    await visibility.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(password.value,'');assert.equal(password.type,'password');
    const readonly=visibility.elements['config-password'];
    assert.equal(readonly.readOnly,true);
    visibility.elements['config-password-toggle'].onclick();
    assert.equal(readonly.type,'password');
    assert.equal(visibility.elements['config-password-toggle'].disabled,true);
    visibility.elements['consumer-password'].value='another private draft';
    visibility.elements['consumer-password-toggle'].onclick();
    assert.equal(visibility.elements['consumer-password'].type,'text');
    await visibility.elements['local-logout'].onclick();
    for (const id of ['local-password','config-password','consumer-password','retirement-password','pico-new-password','pico-confirm-password']) {
        assert.equal(visibility.elements[id].value,'');assert.equal(visibility.elements[id].type,'password');
        assert.equal(visibility.elements[id+'-toggle'].attributes['aria-pressed'],'false');
    }
    password.value='private page-exit draft';toggle.onclick();visibility.events.pagehide();
    assert.equal(password.value,'');assert.equal(password.type,'password');
    const rejectedPassword = await fixture(true,true,false,true);
    rejectedPassword.radio.login=async()=>{throw new Error('wrong password');};
    rejectedPassword.elements['local-password'].value='private rejected draft';
    rejectedPassword.elements['local-password-toggle'].onclick();
    await rejectedPassword.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(rejectedPassword.elements['local-password'].value,'');
    assert.equal(rejectedPassword.elements['local-password'].type,'password');
    assert.equal(rejectedPassword.elements['local-password-toggle'].attributes['aria-pressed'],'false');
    const interruptedSetup = await fixture(true,true,false,true);
    interruptedSetup.elements['local-password'].value='test-password';
    await interruptedSetup.elements['local-login'].onsubmit({preventDefault(){}});
    interruptedSetup.elements['consumer-ssid'].value='preserved draft';
    interruptedSetup.elements['consumer-password'].value='test-password';
    interruptedSetup.elements['consumer-network-form'].oninput();
    await interruptedSetup.elements['consumer-network-form'].onsubmit({preventDefault(){}});
    assert.equal(interruptedSetup.setupSubmits,1);
    assert.equal(interruptedSetup.elements['local-login'].hidden,false);
    assert.equal(interruptedSetup.elements['consumer-check-save'].disabled,true);
    assert.equal(interruptedSetup.elements['consumer-password'].value,'');
    assert.equal(interruptedSetup.elements['consumer-ssid'].value,'preserved draft');
    const receipt = interruptedSetup.context.location.hash;
    assert.ok(receipt.startsWith('#save='));
    assert.doesNotMatch(decodeURIComponent(receipt),/test-password|must-not-survive|submit/);
    const resumed = await fixture(true,true,false,true,receipt);
    assert.equal(resumed.setupSubmits,undefined);
    assert.match(resumed.elements['consumer-save-status'].textContent,/save needs confirmation/);
    await resumed.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(resumed.elements['consumer-network-settings'].disabled,true);
    await resumed.elements['consumer-check-save'].onclick();
    assert.equal(resumed.setupSubmits,undefined);
    assert.equal(resumed.context.location.hash,'');
    for (const malformed of ['#save=%','\n#save='+receipt.slice(6),receipt+'x',
      '#save='+encodeURIComponent(JSON.stringify({kind:'network',device:'1'.repeat(32),generation:'18446744073709551616',digest:'a'.repeat(64)}))]) {
        assert.equal(vm.runInContext('readSetupReceipt('+JSON.stringify(malformed)+')',resumed.context),null);
    }
    await interruptedSetup.elements['local-login'].onsubmit({preventDefault(){}});
    assert.equal(interruptedSetup.elements['consumer-check-save'].disabled,false);
    await interruptedSetup.elements['consumer-check-save'].onclick();
    assert.equal(interruptedSetup.setupSubmits,1);
    assert.match(interruptedSetup.elements['consumer-save-status'].textContent,/saved and verified/);
    const experimental = await fixture();
    experimental.config.allow_unqualified_frequency = true;
    experimental.config.allow_non_amateur_frequency = true;
    await vm.runInContext('refresh(true)',experimental.context);
    experimental.form.locator.value = 'FN42';
    experimental.form.schedules.value = '240 / 0';
    await experimental.elements.config.onsubmit({preventDefault(){}});
    const experimentalSave = JSON.parse(experimental.calls.find(c=>c.path.endsWith('config/update') && c.options.method==='POST').options.body);
    assert.equal(Object.hasOwn(experimentalSave.config,'allow_unqualified_frequency'),false);
    assert.equal(Object.hasOwn(experimentalSave.config,'allow_non_amateur_frequency'),false);
    assert.equal(experimental.config.allow_unqualified_frequency,true);
    assert.equal(experimental.config.allow_non_amateur_frequency,true);
    const localPage = await fixture(true, true, true);
    assert.equal(vm.runInContext('session',localPage.context),localPage.mappedSession);
    assert.ok(localPage.calls.filter(c=>c.path.startsWith('/api/')).every(c=>c.options.headers['X-WsprryPico-Session']===localPage.mappedSession));
    const message = await fixture();
    assert.equal(vm.runInContext('durationText(1719000001000n)',message.context),'28 min 39.000001 s');
    assert.equal(vm.runInContext('durationText(3600000000001n)',message.context),'60 min 0.000000001 s');
    for (const mode of ['qrss','fskcw','dfcw']) {
        for (const count of [31,32]) {
            message.prepareMessage(mode,'?'.repeat(count));
            const plan = vm.runInContext('messagePlan()',message.context);
            assert.equal(plan.events,count*12);
            assert.equal(plan.duration,BigInt((count*(mode==='dfcw'?14:18)-3)*3)*1000000000n+1000n);
        }
        for (const text of ['?'.repeat(33),' '.repeat(32)+'E']) {
            message.prepareMessage(mode,text);
            assert.throws(()=>vm.runInContext('messagePlan()',message.context),/32 characters/);
            assert.equal(message.elements['message-text'].value,text);
        }
        message.prepareMessage(mode,' '.repeat(31)+'E');
        assert.equal(vm.runInContext('messagePlan().events',message.context),2);
    }
    message.maximumDuration='110592000000';message.maximumEvents=162;message.state.job.boot_id='c'.repeat(32);
    await message.elements.refresh.onclick();message.prepareMessage('qrss','?'.repeat(32));
    assert.throws(()=>vm.runInContext('messagePlan()',message.context),/Maximum: 1 min 50.592 s/);
    message.elements['message-dot'].value='0.1';
    assert.throws(()=>vm.runInContext('messagePlan()',message.context),/device limit of 162/);
    const unknown=await fixture();
    for(const output of [null,undefined,true]){
        unknown.state.job.output_active=output;await unknown.elements.refresh.onclick();
        assert.equal(unknown.elements['message-settings'].disabled,true);
    }
    for(const state of ['loaded','armed','running']){
        const foreign=await fixture();foreign.state.job.owner_id='f'.repeat(32);foreign.state.job.state=state;
        await foreign.elements.refresh.onclick();
        for(const control of ['message-settings','settings'])assert.equal(foreign.elements[control].disabled,true);
    }
    const fresh = await fixture(true, false);
    assert.equal(fresh.form.ntp_ipv4.value,'pool.ntp.org');
    const f = await fixture();
    assert.equal(f.form.ntp_ipv4.value,'192.0.2.1');
    assert.equal(f.elements.settings.disabled,false);
    f.form.callsign.value = 'N0NEW'; f.form.password.value = 'unsaved-test-password'; f.elements.config.oninput();
    await f.elements.refresh.onclick();
    assert.equal(f.form.callsign.value,'N0NEW'); assert.equal(f.form.password.value,'unsaved-test-password'); assert.equal(f.configReads(),1);
    f.elements['config-password-toggle'].onclick();
    assert.equal(f.form.password.type,'text');
    f.form.schedules.value = '240 / 0';
    f.failConfig = true; await f.elements.config.onsubmit({preventDefault(){}});
    assert.match(f.elements.notice.textContent,/edits are preserved/); assert.equal(f.form.password.value,'unsaved-test-password'); assert.equal(f.form.password.type,'password'); assert.equal(f.elements['config-password-toggle'].attributes['aria-pressed'],'false'); assert.equal(f.configReads(),1);
    f.state.network.configured_hostname = 'wsprrypico-' + 'a'.repeat(32) + '.local';
    for (const state of ['active','conflict','failed','probing','waiting_address']) {
        f.state.network.mdns_state = state; await f.elements.refresh.onclick();
        assert.equal(f.form.callsign.value,'N0NEW');
        assert.equal(f.form.password.value,'unsaved-test-password');
        assert.equal(f.elements['device-name'].textContent,f.state.network.configured_hostname);
    }
    f.state.network.mdns_state = 'conflict'; await f.elements.refresh.onclick();
    assert.match(f.elements['discovery-help'].textContent,/will not rename/);
    f.offline=true;await f.elements.refresh.onclick();
    assert.match(f.elements['device-name-state'].textContent,/Last confirmed/);
    assert.equal(f.elements.settings.disabled,true);
    assert.equal(f.elements['native-stop'].disabled,true);
    const reboot = await fixture();
    await reboot.elements.restart.onclick();
    await new Promise(setImmediate);
    assert.match(reboot.elements['restart-status'].textContent,/Same Pico and new boot confirmed/);
    assert.equal(reboot.calls.filter(c=>c.path.endsWith('restart')).length,1);
    for (const mode of ['lost','unchanged']) {
        const failed = await fixture(); failed.restartMode = mode;
        await failed.elements.restart.onclick();
        assert.equal(failed.calls.filter(c=>c.path.endsWith('restart')).length,1);
        assert.doesNotMatch(failed.elements.notice.textContent,/Device restarted/);
        await new Promise(setImmediate);
        assert.match(failed.elements['restart-status'].textContent,/could not be confirmed within 90 seconds/);
    }
    reboot.state.job.owner_id = 'c'.repeat(32); await reboot.elements.refresh.onclick();
    assert.equal(reboot.elements.restart.disabled,true);
    const pins = await fixture();
    const form = pins.elements.config.elements;
    assert.equal(form.rf_gp.value,'2'); assert.equal(form.button_gp.value,'14');
    assert.equal(form.indicator.value,'onboard_led'); assert.equal(form.indicator_gp.disabled,true);
    assert.equal(form.button_gp.options.find(o=>o.value==='2').disabled,true);
    assert.equal(form.rf_gp.options.find(o=>o.value==='14').disabled,true);
    form.rf_gp.value='0'; form.rf_gp.onchange();
    form.indicator.value='external'; form.indicator.onchange();
    assert.notEqual(form.indicator_gp.value,'0'); assert.notEqual(form.indicator_gp.value,'14');
    assert.equal(form.indicator_gp.disabled,false);
    form.button_gp.value=''; form.button_gp.onchange();
    assert.equal(form.rf_gp.options.find(o=>o.value==='14').disabled,false);
    form.indicator.value='disabled'; form.indicator.onchange();
    assert.equal(form.indicator_gp.disabled,true);

    const localInvalid = await fixture();localInvalid.form.schedules.value='invalid';const localCount=localInvalid.calls.length;
    await localInvalid.elements.config.onsubmit({preventDefault(){}});assert.equal(localInvalid.calls.length,localCount);
    const ordinary=await fixture();
    assert.equal(ordinary.elements['saved-settings'].hidden,true);
    assert.equal(ordinary.elements['consumer-setup'].hidden,true);
    assert.equal(ordinary.elements['consumer-save-recovery'].hidden,true);
    assert.equal(ordinary.elements['setup-result-reveal'].hidden,true);
    assert.equal(ordinary.elements['saved-active-status'].textContent,'');
    const newer=await fixture();newer.form.schedules.value='240 / 0';newer.elements.config.oninput();
    await newer.elements['read-saved'].onclick();newer.savedRevision='"newer-revision"';
    const writesBefore=newer.calls.filter(c=>c.options.method!=='GET').length;
    await newer.elements['review-saved'].onclick();
    assert.equal(vm.runInContext('writeState',newer.context),'readback');assert.equal(newer.elements['save-config'].disabled,true);
    assert.equal(newer.form.schedules.value,'240 / 0');assert.equal(newer.elements['saved-settings'].hidden,false);
    assert.equal(newer.calls.filter(c=>c.options.method!=='GET').length,writesBefore);
    await newer.elements['read-saved'].onclick();await newer.elements['review-saved'].onclick();
    assert.equal(newer.elements['saved-settings'].hidden,true);assert.equal(newer.elements['save-config'].disabled,false);
    for (const mode of ['before','lost','json','empty','wrong','expiry','pins','null']) {
        const uncertain=await fixture();uncertain.form.schedules.value='240 / 0';uncertain.elements.config.oninput();uncertain.configSaveMode=mode;
        await uncertain.elements.config.onsubmit({preventDefault(){}});
        assert.equal(uncertain.form.schedules.value,'240 / 0');assert.equal(uncertain.configCommits||0,mode==='before'?0:1);
        assert.equal(uncertain.elements['save-config'].disabled,true);assert.equal(vm.runInContext('writeState',uncertain.context),'readback');
        await uncertain.elements.refresh.onclick();assert.equal(uncertain.elements['save-config'].disabled,true);
        uncertain.configSaveMode=null;await uncertain.elements['read-saved'].onclick();assert.equal(uncertain.elements['save-config'].disabled,true);
        assert.equal(uncertain.form.schedules.value,'240 / 0');assert.match(uncertain.elements['saved-readback'].textContent,/"active": null/);
        if(mode==='before') assert.match(uncertain.elements['draft-comparison'].textContent,/Schedules[\s\S]*Browser draft:\s+240 \/ 0[\s\S]*Complete saved settings:\s+120 \/ 0/);
        const comparisonCalls=uncertain.calls.length;uncertain.form.password.value='PRIVATE-DRAFT-PASSWORD';uncertain.elements.config.oninput();
        assert.equal(uncertain.calls.length,comparisonCalls);assert.ok(!uncertain.elements['draft-comparison'].textContent.includes('PRIVATE-DRAFT-PASSWORD'));
        assert.match(uncertain.elements['draft-comparison'].textContent,/Password values are hidden/);
        await uncertain.elements['review-saved'].onclick();assert.equal(uncertain.elements['save-config'].disabled,false);
    }
    for (const expires of [2208988800,4102444799]) {
        const future=await fixture();future.config.expires_utc_s=expires;await vm.runInContext('refresh(true)',future.context);assert.ok(future.form.expiry.value.startsWith(expires===2208988800?'2040':'2099'));
        future.form.schedules.value='240 / 0';future.elements.config.oninput();await future.elements['read-saved'].onclick();assert.equal(future.form.schedules.value,'240 / 0');await future.elements['review-saved'].onclick();assert.equal(future.elements['save-config'].disabled,false);
    }
    const legacyIdentity=await fixture();
    legacyIdentity.config.station.callsign='AA0NT/P/M';
    await vm.runInContext('refresh(true)',legacyIdentity.context);
    legacyIdentity.form.schedules.value='240 / 0';legacyIdentity.elements.config.oninput();
    await legacyIdentity.elements.config.onsubmit({preventDefault(){}});
    const legacySaves=()=>legacyIdentity.calls.filter(c=>c.path.endsWith('config/update')&&c.options.method==='POST');
    assert.equal(legacySaves().length,1);
    assert.equal(Object.hasOwn(JSON.parse(legacySaves()[0].options.body).config,'station'),false);
    assert.equal(legacyIdentity.config.station.callsign,'AA0NT/P/M');
    legacyIdentity.form.callsign.value='AA0NT/P';legacyIdentity.elements.config.oninput();
    await legacyIdentity.elements.config.onsubmit({preventDefault(){}});
    assert.equal(legacySaves().length,1); // Unchanged schedule sends no mutation; station draft stays independent.
    assert.equal(legacyIdentity.config.station.callsign,'AA0NT/P/M');
    const emptyV2=await fixture(true,false);
    emptyV2.appV2={schema:'application',target:{scope:'member',device_id:'1'.repeat(32),boot_id:emptyV2.state.job.boot_id},
      station:{station:null},hardware:{saved:null,active:null,pending_restart:false,application_error:null},recurrence:{},
      capabilities:{station_encoding:'wspr_type123_auto'},reboot_required:false,wspr_plan:null};
    await emptyV2.elements['read-saved'].onclick();
    assert.equal(vm.runInContext('writeState',emptyV2.context),'review');
    assert.equal(emptyV2.elements['saved-settings'].hidden,false);
    const changed=await fixture(true,true,false,true);changed.elements['local-password'].value='test-password';await changed.elements['local-login'].onsubmit({preventDefault(){}});
    changed.form.schedules.value='240 / 0';changed.elements.config.oninput();changed.config.station={callsign:'K1ABC',locator:'FN42',power_dbm:30};changed.config.wifi={ssid:'new-network',password:null,ntp_ipv4:'pool.ntp.org'};
    await changed.elements['read-saved'].onclick();await changed.elements['review-saved'].onclick();await changed.elements.config.onsubmit({preventDefault(){}});
    const outgoing=JSON.parse(changed.calls.filter(c=>c.path.endsWith('config/update')&&c.options.method==='POST').at(-1).options.body);
    assert.equal(Object.hasOwn(outgoing.config,'station'),false);assert.equal(Object.hasOwn(outgoing.config,'wifi'),false);assert.equal(outgoing.config.schedules[0].period_s,240);
    assert.equal(changed.config.station.callsign,'K1ABC');assert.equal(changed.config.wifi.ssid,'new-network');
    const numeric=await fixture();
    vm.runInContext("saveProgressFields=async fields=>{globalThis.numericFields=fields;return {};}",numeric.context);
    numeric.form.callsign.value='BB1BB';numeric.form.power_dbm.value='2147483648';
    vm.runInContext("progressEdits.set('callsign',1);progressEdits.set('power_dbm',2)",numeric.context);
    await vm.runInContext("saveConfigProgress('station')",numeric.context);
    assert.equal(numeric.context.numericFields.callsign,'BB1BB');
    assert.equal(numeric.context.numericFields.power_dbm,'2147483648');
    assert.equal(vm.runInContext("progressNumber('30.0')",numeric.context),30);
    assert.equal(vm.runInContext("progressNumber('3e1')",numeric.context),30);
    numeric.form.schedules.value='2147483648 / 0';numeric.form.enabled.checked=true;numeric.form.expiry.value='2040-01-01T00:00';
    vm.runInContext("progressEdits.clear();for(const k of ['schedules','enabled','expires_utc_s'])progressEdits.set(k,1)",numeric.context);
    await vm.runInContext("saveConfigProgress('radio')",numeric.context);
    assert(!Object.hasOwn(numeric.context.numericFields,'enabled'),'a draft never carries permission');
    assert.equal(numeric.context.numericFields.schedules[0].period_s,'2147483648');
    assert.equal(numeric.context.numericFields.expires_utc_s,'2208988800');
    console.log('Browser native scheduling, draft preservation, conflicts, bindings and recovery passed');
})().catch(error=>{console.error(error);process.exitCode=1;});

{
 const context=vm.createContext({});
 vm.runInContext(fs.readFileSync(__dirname+'/../src/network/web/'+(process.env.WSPRRY_PICO_BROWSER_SHIPPED?'config-validation.min.js':'config-validation.js'),'utf8'),context);
 const saved={enabled:false,gpio_drive_ma:12,station:{callsign:'',locator:'',power_dbm:0},wifi:{ssid:'',password:null,ntp_ipv4:'pool.ntp.org'},schedules:[]};
 const valid=x=>context.validSavedConfig(x);
 assert(valid(saved));
 assert(!valid({...saved,enabled:true}));
 assert(!valid({...saved,station:{...saved.station,callsign:'AA0NT'}}));
 assert(!valid({...saved,station:{...saved.station,locator:'EM18'}}));
 assert(!valid({...saved,station:{...saved.station,power_dbm:1}}));
 assert(!valid({...saved,station:{...saved.station,extra:1}}));
}
