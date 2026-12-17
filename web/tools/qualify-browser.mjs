import assert from "node:assert/strict";
import {qualifySubmitScroll} from "./qualify-submit-scroll.mjs";
import {qualifyInspection} from "./qualify-inspection.mjs";
import {qualifyContextMenus} from "./qualify-context-menus.mjs";
import {qualifyListWindowing} from "./qualify-list-windowing.mjs";
import {qualifyUiInventory} from "./qualify-ui-inventory.mjs";
import {qualifyCatchup} from "./qualify-catchup.mjs";
import {qualifyAsyncQuestions} from "./qualify-async-questions.mjs";
import {qualifyMcpApprovals} from "./qualify-mcp-approvals.mjs";
import {spawn} from "node:child_process";
import {constants as fsConstants} from "node:fs";
import {access, mkdir, mkdtemp, readFile, rm, writeFile} from "node:fs/promises";
import {createServer} from "node:http";
import {tmpdir} from "node:os";
import {dirname, extname, join, resolve, sep} from "node:path";
import {fileURLToPath} from "node:url";
import {timingLimit} from "./timing-policy.mjs";

const toolDirectory = dirname(fileURLToPath(import.meta.url));
const selectionFixture = JSON.parse(await readFile(resolve(toolDirectory, "../../tests/fixtures/file-selection.json"), "utf8"));
const artifactDirectory = process.env.CODEXUI_WEB_ARTIFACT_DIR
    ? resolve(process.env.CODEXUI_WEB_ARTIFACT_DIR) : resolve(toolDirectory, "../app-dist");
const wait = milliseconds => new Promise(complete => setTimeout(complete, milliseconds));

async function chromeExecutable() {
    const candidates = [process.env.CHROME_BIN, "/opt/google/chrome/chrome", "/usr/bin/google-chrome",
        "/usr/bin/google-chrome-stable", "/usr/bin/chromium", "/usr/bin/chromium-browser"].filter(Boolean);
    for (const candidate of candidates) {
        try { await access(candidate, fsConstants.X_OK); return candidate; }
        catch { /* Try the next canonical installation path. */ }
    }
    throw new Error("Real-browser qualification requires Chrome or Chromium; set CHROME_BIN to its executable");
}

function contentType(path) {
    return ({".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8",
        ".css": "text/css; charset=utf-8", ".svg": "image/svg+xml"})[extname(path)] ?? "application/octet-stream";
}

async function staticServer() {
    const server = createServer(async (request, response) => {
        try {
            const pathname = decodeURIComponent(new URL(request.url ?? "/", "http://127.0.0.1").pathname);
            const path = resolve(artifactDirectory, pathname === "/" ? "index.html" : `.${pathname}`);
            if (path !== artifactDirectory && !path.startsWith(`${artifactDirectory}${sep}`)) throw new Error("invalid path");
            const body = await readFile(path);
            response.writeHead(200, {"content-type": contentType(path), "cache-control": "no-store"});
            response.end(body);
        } catch {
            response.writeHead(404, {"content-type": "text/plain; charset=utf-8"});
            response.end("Not found");
        }
    });
    server.on("upgrade", (_request, socket) => socket.destroy());
    await new Promise((complete, reject) => {
        server.once("error", reject);
        server.listen(0, "127.0.0.1", complete);
    });
    const address = server.address();
    assert(address && typeof address === "object");
    return {server, url: `http://127.0.0.1:${address.port}/`};
}

async function availableLoopbackPort() {
    const probe = createServer();
    await new Promise((complete, reject) => {
        probe.once("error", reject);
        probe.listen(0, "127.0.0.1", complete);
    });
    const address = probe.address();
    assert(address && typeof address === "object");
    await new Promise((complete, reject) => probe.close(error => error ? reject(error) : complete()));
    return address.port;
}

class DevTools {
    #id = 0;
    #pending = new Map();
    #socket;

    constructor(socket) {
        this.#socket = socket;
        socket.addEventListener("message", event => {
            const message = JSON.parse(String(event.data));
            const pending = this.#pending.get(message.id);
            if (!pending) return;
            this.#pending.delete(message.id);
            if (message.error) pending.reject(new Error(message.error.message));
            else pending.resolve(message.result);
        });
    }

    static async connect(url) {
        const socket = new WebSocket(url);
        await new Promise((complete, reject) => {
            socket.addEventListener("open", complete, {once: true});
            socket.addEventListener("error", reject, {once: true});
        });
        return new DevTools(socket);
    }

    call(method, params = {}) {
        const id = ++this.#id;
        return new Promise((resolveCall, reject) => {
            this.#pending.set(id, {resolve: resolveCall, reject});
            this.#socket.send(JSON.stringify({id, method, params}));
        });
    }

    async evaluate(expression) {
        const result = await this.call("Runtime.evaluate", {expression, awaitPromise: true, returnByValue: true});
        if (result.exceptionDetails) throw new Error(result.exceptionDetails.exception?.description
            ?? result.exceptionDetails.text ?? "Browser evaluation failed");
        return result.result.value;
    }

    close() { this.#socket.close(); }
}

async function pageTarget(port) {
    const deadline = Date.now() + 15_000;
    while (Date.now() < deadline) {
        try {
            const targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
            const page = targets.find(target => target.type === "page");
            if (page) return page.webSocketDebuggerUrl;
        } catch { /* Chrome may still be starting. */ }
        await wait(25);
    }
    throw new Error("Chrome did not expose the CodexUI page target");
}

async function setWidth(devTools, width) {
    await devTools.call("Emulation.setDeviceMetricsOverride", {width, height: 900, deviceScaleFactor: 1, mobile: false});
    await waitUntil(devTools, `innerWidth===${width}`, `${width}px viewport`);
}

async function waitUntil(devTools, expression, description) {
    for (let attempt = 0; attempt < 100; ++attempt) {
        if (await devTools.evaluate(`Boolean(${expression})`)) return;
        await wait(25);
    }
    throw new Error(`Timed out waiting for ${description}`);
}

async function performanceSnapshot(devTools) {
    const {metrics} = await devTools.call("Performance.getMetrics");
    return Object.fromEntries(metrics.map(metric => [metric.name, metric.value]));
}

function performanceDelta(before, after) {
    const duration = name => Number(((after[name] - before[name]) * 1000).toFixed(2));
    return {
        taskMilliseconds: duration("TaskDuration"),
        scriptMilliseconds: duration("ScriptDuration"),
        layoutMilliseconds: duration("LayoutDuration"),
        styleMilliseconds: duration("RecalcStyleDuration"),
        layouts: after.LayoutCount - before.LayoutCount,
        styleRecalculations: after.RecalcStyleCount - before.RecalcStyleCount,
    };
}

const applicationPerformanceLimits = Object.freeze({
    hydrateWallMilliseconds: 141,
    hydrateTaskMilliseconds: 154,
    idleTaskMilliseconds: 1,
    semanticNoOpTaskMilliseconds: 25,
    streamIngestMilliseconds: 20,
    streamSettledMilliseconds: 47,
    streamTaskMilliseconds: 48,
});
const performanceFailures = [];
function checkPerformance(condition, message) {
    if (!condition) performanceFailures.push(message);
}
function checkTiming(condition, message) {
    checkPerformance(timingLimit(condition, message), message);
}

const applicationProfileSetup = `(async()=>{
    globalThis.codexuiSelectionFixture=${JSON.stringify(selectionFixture)};
    const delay=milliseconds=>new Promise(complete=>setTimeout(complete,milliseconds));
    const waitFor=async(predicate,description)=>{for(let attempt=0;attempt<400;++attempt){
        if(predicate())return;await delay(5);}throw new Error("Timed out waiting for "+description);};
    class ProfileWebSocket{
        constructor(){this.protocol="codex";this.readyState=0;this.bufferedAmount=0;this.binaryType="arraybuffer";
            this.onopen=null;this.onmessage=null;this.onerror=null;this.onclose=null;this.sent=[];
            this.pendingCatalogs=[];this.turnPages=0;this.itemPages=0;this.deliveredItems=0;
            globalThis.codexuiProfileSocket=this;queueMicrotask(()=>{this.readyState=1;this.onopen?.();});}
        send(data){const message=JSON.parse(data);this.sent.push(message);const payload=message.kind==="appserver"?message.payload:null;
            if(!payload?.method||payload.method==="thread/resume"||payload.method==="thread/settings/update")return;
            if(payload.method==="thread/read"){
                if(payload.params.includeTurns!==false){throw new Error("Profile hydration must use pagination");}
                queueMicrotask(()=>this.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:payload.id,
                    result:{thread:{id:payload.params.threadId,forkedFromId:null,parentThreadId:null}}}}));
                return;}
            if(payload.method==="thread/turns/list"||payload.method==="thread/items/list"){
                this.historyPage(payload);
                return;}
            const result=payload.method==="thread/list"?{data:[{id:"profile",status:{type:"idle"}}],nextCursor:null}
                :payload.method==="model/list"?{data:[
                    {id:"gpt-a",model:"gpt-a",displayName:"GPT A",description:"Primary model",isDefault:true,
                        supportedReasoningEfforts:[{reasoningEffort:"low"},{reasoningEffort:"medium"}],
                        defaultReasoningEffort:"medium",serviceTiers:[{id:"fast",name:"Fast",description:"Fast tier"}],
                        defaultServiceTier:"fast",supportsPersonality:true},
                    {id:"gpt-b",model:"gpt-b",displayName:"GPT B",description:"No style model",
                        supportedReasoningEfforts:[{reasoningEffort:"medium"}],supportsPersonality:false}]}
                :payload.method==="permissionProfile/list"?{data:[{id:":workspace",description:"Workspace access"}]}
                :payload.method==="fs/getMetadata"?{isFile:globalThis.codexuiSelectionFixture.entries.some(entry=>entry.isFile&&payload.params.path.endsWith("/"+entry.fileName)),isDirectory:!globalThis.codexuiSelectionFixture.entries.some(entry=>entry.isFile&&payload.params.path.endsWith("/"+entry.fileName)),isSymlink:false,createdAtMs:0,modifiedAtMs:0}
                :payload.method==="fs/writeFile"?{}
                :payload.method==="fs/readDirectory"?{entries:globalThis.codexuiSelectionFixture.entries}
                :payload.method==="project/list"?{data:[{id:"workspace-project",name:"Workspace project",roots:[{path:"/server/first"},{path:"/server/second"}]}]}:{data:[]};
            if(payload.method==="model/list"||payload.method==="permissionProfile/list"){
                this.pendingCatalogs.push({id:payload.id,result});return;}
            queueMicrotask(()=>this.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:payload.id,result}}));}
        historyPage(payload){
            const params=payload.params;const turns=payload.method==="thread/turns/list";
            if(params.threadId!=="profile"||params.limit!==80||params.sortDirection!=="desc"
                ||(turns&&params.itemsView!=="summary"))throw new Error("Unexpected history page parameters");
            const source=turns?this.turns:this.turns.find(turn=>turn.id===params.turnId)?.items;
            if(!source)throw new Error("Unknown history turn");
            const offset=Number(params.cursor??0);const page=source.toReversed().slice(offset,offset+params.limit);
            const data=turns?page.map(({items,...summary})=>({...summary,items:[]}))
                :page.map(item=>({turnId:params.turnId,item}));
            const nextCursor=offset+page.length<source.length?String(offset+page.length):null;
            if(turns)++this.turnPages;else{++this.itemPages;this.deliveredItems+=data.length;}
            queueMicrotask(()=>this.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:payload.id,
                result:{data,nextCursor}}}));}
        releaseCatalogs(){for(const pending of this.pendingCatalogs)
            this.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:pending.id,result:pending.result}});
            this.pendingCatalogs=[];}
        receive(message){this.onmessage?.({data:JSON.stringify(message)});}
        close(_code,reason=""){this.readyState=3;this.onclose?.({reason});}
    }
    ProfileWebSocket.CONNECTING=0;ProfileWebSocket.OPEN=1;ProfileWebSocket.CLOSING=2;ProfileWebSocket.CLOSED=3;
    globalThis.WebSocket=ProfileWebSocket;
    document.querySelector(".connection-control button").click();
    await waitFor(()=>globalThis.codexuiProfileSocket?.readyState===1,"profile WebSocket");
    const socket=globalThis.codexuiProfileSocket;
    socket.receive({kind:"bridge.connection",event:"opened",connectionId:"profile",role:"controller"});
    socket.receive({kind:"bridge.provider",state:"ready",providerGeneration:1});
    await waitFor(()=>document.querySelector(".thread-row"),"profile thread row");
    const reasoning=document.querySelector('[aria-label="Show reasoning cards"]');
    reasoning?.click();
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    document.querySelector(".thread-row").click();
    await waitFor(()=>socket.sent.some(message=>message.kind==="appserver"&&message.payload.method==="thread/resume"),
        "profile metadata resume");
    const resume=socket.sent.findLast(message=>message.kind==="appserver"&&message.payload.method==="thread/resume");
    await waitFor(()=>socket.pendingCatalogs.length===2,"deferred settings catalogs");
    const settingsToggle=document.querySelector(".additional-settings > button");settingsToggle.click();
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const grid=document.querySelector(".settings-grid");
    const selectFor=caption=>[...grid.querySelectorAll("label")].find(
        label=>label.querySelector("span")?.textContent===caption)?.querySelector("select");
    const modelSelect=selectFor("Model");const profileSelect=selectFor("Permission profile");
    socket.releaseCatalogs();
    await waitFor(()=>modelSelect?.querySelector('option[value="gpt-a"]')&&
        profileSelect?.querySelector('option[value=":workspace"]'),"visible settings catalog refresh");
    const catalogUpdated=modelSelect===selectFor("Model")&&profileSelect===selectFor("Permission profile");
    settingsToggle.click();
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    globalThis.codexuiApplicationProfile={socket,resume};
    return {resumeRequests:socket.sent.filter(message=>message.kind==="appserver"&&message.payload.method==="thread/resume").length,
        resumeParams:resume.payload.params,catalogUpdated};
})()`;

const exactInteractionLifetimeCheck = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;const socket=profile.socket;
    const editor=document.querySelector('.composer textarea');
    const setEditorValue=Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,'value').set;
    setEditorValue.call(editor,'retain authored text');editor.dispatchEvent(new Event('input',{bubbles:true}));
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    const turnStartsBefore=socket.sent.filter(message=>message.kind==='appserver'&&message.payload.method==='turn/start').length;
    socket.receive({kind:'bridge.controller',controllerConnectionId:'another-client'});
    editor.form.requestSubmit();
    const composerImmediate=editor.value;
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const composerSettled=editor.value;const turnStartsAfter=socket.sent.filter(
        message=>message.kind==='appserver'&&message.payload.method==='turn/start').length;
    socket.receive({kind:'bridge.controller',controllerConnectionId:'profile'});
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    setEditorValue.call(editor,'');editor.dispatchEvent(new Event('input',{bubbles:true}));

    const receiveThread=(id,preview,parentThreadId)=>socket.receive({kind:'appserver',payload:{jsonrpc:'2.0',
        method:'thread/started',params:{thread:{id,preview,status:{type:'idle'},...(parentThreadId?{parentThreadId}:{})}}}});
    receiveThread('reparent-parent','Reparent parent');receiveThread('reparent-child','Reparent child','reparent-parent');
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const treeItem=title=>[...document.querySelectorAll('.thread-title')]
        .find(label=>label.textContent===title)?.closest('[role="treeitem"]');
    const parent=treeItem('Reparent parent');
    if(parent.getAttribute('aria-expanded')==='false'){parent.querySelector('.tree-toggle').click();}
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    const childBefore=treeItem('Reparent child');const triggerBefore=childBefore.querySelector('.thread-menu-trigger');
    triggerBefore.focus();const levelBefore=childBefore.getAttribute('aria-level');
    socket.receive({kind:'appserver',payload:{jsonrpc:'2.0',method:'thread/deleted',params:{threadId:'reparent-parent'}}});
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const childAfter=treeItem('Reparent child');const triggerAfter=childAfter.querySelector('.thread-menu-trigger');
    const rowRetained=childAfter===childBefore&&triggerAfter===triggerBefore;
    const focusRetained=document.activeElement===triggerBefore;const levelAfter=childAfter.getAttribute('aria-level');
    triggerAfter.click();await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const menu=document.querySelector('.thread-context-menu');const menuFocused=menu?.contains(document.activeElement)??false;
    document.dispatchEvent(new KeyboardEvent('keydown',{key:'Escape',bubbles:true,cancelable:true}));
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    const menuClosed=!document.querySelector('.thread-context-menu');
    const focusReturned=document.activeElement===triggerAfter&&triggerAfter.isConnected;
    socket.receive({kind:'appserver',payload:{jsonrpc:'2.0',method:'thread/deleted',params:{threadId:'reparent-child'}}});
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    return {composerImmediate,composerSettled,turnStartsBefore,turnStartsAfter,rowRetained,focusRetained,
        levelBefore,levelAfter,menuFocused,menuClosed,focusReturned};
})()`;

const applicationProfileHydrate = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;
    // One bounded turn page retains the original 10,000-item / 80-card initial-render workload.
    const turns=Array.from({length:80},(_,turn)=>({id:"turn-"+turn,status:turn===79?"inProgress":"completed",
        items:Array.from({length:125},(_,item)=>({id:"item-"+turn+"-"+item,
            type:(item+2)%3===0?"agentMessage":(item+2)%3===1?"reasoning":"commandExecution",
            text:(item+2)%3===0?"Answer "+item:undefined,summary:(item+2)%3===1?["Thinking"]:undefined,
            command:(item+2)%3===2?"true":undefined,status:"completed"}))}));
    profile.socket.turns=turns;
    const started=performance.now();
    profile.socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:profile.resume.payload.id,result:{thread:{
        id:"profile",model:"gpt-a",approvalPolicy:"future-policy",status:{type:"active"}}}}});
    for(let attempt=0;profile.socket.deliveredItems!==10000;++attempt){
        if(attempt===400)throw new Error("Timed out waiting for paginated items");
        await new Promise(complete=>setTimeout(complete,5));}
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    return {wallMilliseconds:performance.now()-started,authoritativeItems:profile.socket.deliveredItems,
        turnPages:profile.socket.turnPages,itemPages:profile.socket.itemPages,
        visibleCards:document.querySelectorAll(".conversation-card").length,
        hasHistoryBoundary:Boolean(document.querySelector(".load-more"))};
})()`;

const applicationProfilePrepare = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;
    document.querySelector(".additional-settings > button").click();
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const grid=document.querySelector(".settings-grid");if(!grid)throw new Error("Settings grid did not open");
    const controls=[...grid.querySelectorAll("select,input")];const options=[...grid.querySelectorAll("option")];
    controls[0]?.focus();
    const cards=[...document.querySelectorAll(".conversation-card")];const targetCard=cards.at(-1);
    const targetText=targetCard?.querySelector(".safe-markdown p")?.firstChild;
    const scroll=document.querySelector(".conversation-scroll");
    if(!targetCard||!targetText)throw new Error("Stream target did not render");
    const mutations={settingsStructuralMutations:0,conversationStructuralMutations:0,targetTextMutations:0};
    const settingsObserver=new MutationObserver(records=>{for(const record of records)
        if(record.type==="childList")mutations.settingsStructuralMutations+=record.addedNodes.length+record.removedNodes.length;});
    settingsObserver.observe(grid,{childList:true,subtree:true});
    const conversationObserver=new MutationObserver(records=>{for(const record of records){
        if(record.type==="childList")mutations.conversationStructuralMutations+=record.addedNodes.length+record.removedNodes.length;
        else if(record.target===targetText)++mutations.targetTextMutations;}});
    conversationObserver.observe(document.querySelector(".conversation-scroll"),{childList:true,characterData:true,subtree:true});
    profile.grid=grid;profile.controls=controls;profile.options=options;profile.cards=cards;
    profile.targetCard=targetCard;profile.targetText=targetText;profile.settingsObserver=settingsObserver;
    profile.conversationObserver=conversationObserver;profile.mutations=mutations;
    profile.headerMutations=[];
    profile.headerObserver=new MutationObserver(records=>profile.headerMutations.push(...records.map(record=>({
        node:record.target.outerHTML,attribute:record.attributeName,oldValue:record.oldValue}))));
    profile.headerObserver.observe(document.querySelector(".conversation-heading"),{attributes:true,attributeOldValue:true,subtree:true});
    profile.activityText=document.querySelector(".conversation-activity")?.textContent||"";
    profile.scroll=scroll;profile.focused=controls[0];profile.scrollTop=scroll.scrollTop;
    profile.followingGap=scroll.scrollHeight-scroll.scrollTop-scroll.clientHeight;
    return {settingsControls:controls.length};
})()`;

const applicationProfileNoOp = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;
    profile.socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",method:"thread/settings/updated",params:{
        threadId:"profile",threadSettings:{model:"gpt-a"}}}});
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    profile.headerObserver.disconnect();
    const grid=profile.grid;const controls=profile.controls;const options=profile.options;
    const nextControls=[...grid.querySelectorAll("select,input")];const nextOptions=[...grid.querySelectorAll("option")];
    return {gridStable:grid===document.querySelector(".settings-grid"),
        controlsStable:controls.length===nextControls.length&&controls.every((node,index)=>node===nextControls[index]),
        optionsStable:options.length===nextOptions.length&&options.every((node,index)=>node===nextOptions[index]),
        focusStable:document.activeElement===profile.focused,scrollStable:profile.scroll.scrollTop===profile.scrollTop,
        headerMutations:profile.headerMutations,activityBefore:profile.activityText,
        activityAfter:document.querySelector(".conversation-activity")?.textContent||"",
        ...profile.mutations};
})()`;

const applicationProfileStream = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;profile.mutations.settingsStructuralMutations=0;
    profile.mutations.conversationStructuralMutations=0;profile.mutations.targetTextMutations=0;
    profile.headerMutations=[];
    profile.headerObserver.observe(document.querySelector(".conversation-heading"),{attributes:true,attributeOldValue:true,subtree:true});
    const beforeText=profile.targetText.data;const started=performance.now();
    for(let index=0;index<2000;++index)profile.socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",
        method:"item/agentMessage/delta",params:{threadId:"profile",turnId:"turn-79",itemId:"item-79-124",delta:"x"}}});
    const ingestMilliseconds=performance.now()-started;
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const cards=[...document.querySelectorAll(".conversation-card")];const controls=[...profile.grid.querySelectorAll("select,input")];
    const options=[...profile.grid.querySelectorAll("option")];profile.settingsObserver.disconnect();profile.conversationObserver.disconnect();profile.headerObserver.disconnect();
    return {headerMutations:profile.headerMutations,ingestMilliseconds,settledMilliseconds:performance.now()-started,streamedDeltas:2000,
        textGrowth:profile.targetText.data.length-beforeText.length,targetCardStable:profile.targetCard===cards.at(-1),
        targetTextStable:profile.targetText===profile.targetCard.querySelector(".safe-markdown p")?.firstChild,
        cardsStable:profile.cards.length===cards.length&&profile.cards.every((node,index)=>node===cards[index]),
        focusStable:document.activeElement===profile.focused,followingGapBefore:profile.followingGap,
        followingGapAfter:profile.scroll.scrollHeight-profile.scroll.scrollTop-profile.scroll.clientHeight,
        controlsStable:profile.controls.length===controls.length&&profile.controls.every((node,index)=>node===controls[index]),
        optionsStable:profile.options.length===options.length&&profile.options.every((node,index)=>node===options[index]),
        ...profile.mutations};
})()`;

const applicationProfileDetachedStream = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;const scroll=profile.scroll;
    const anchor=profile.cards.at(-30);const source=profile.cards.at(-58);
    const contentTop=anchor.getBoundingClientRect().top-scroll.getBoundingClientRect().top+scroll.scrollTop;
    scroll.scrollTop=contentTop-32;scroll.dispatchEvent(new Event("scroll"));
    await new Promise(complete=>requestAnimationFrame(()=>complete()));
    const beforeTop=anchor.getBoundingClientRect().top-scroll.getBoundingClientRect().top;
    const beforeGap=scroll.scrollHeight-scroll.scrollTop-scroll.clientHeight;
    const sourceText=source.querySelector(".safe-markdown p")?.firstChild;const beforeLength=sourceText?.data.length||0;
    profile.socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",method:"item/agentMessage/delta",params:{
        threadId:"profile",turnId:"turn-79",itemId:"item-79-67",delta:" detached".repeat(300)}}});
    await new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    return {anchorStable:anchor===profile.cards.at(-30),anchorTopDelta:Math.abs(
        anchor.getBoundingClientRect().top-scroll.getBoundingClientRect().top-beforeTop),
        detachedBefore:beforeGap,detachedAfter:scroll.scrollHeight-scroll.scrollTop-scroll.clientHeight,
        sourceGrowth:(sourceText?.data.length||0)-beforeLength};
})()`;

const applicationSettingsDomContract = `(async()=>{
    const profile=globalThis.codexuiApplicationProfile;const grid=profile.grid;
    const frame=()=>new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const waitFor=async(predicate,description)=>{for(let attempt=0;attempt<200;++attempt){
        if(predicate())return;await new Promise(complete=>setTimeout(complete,5));}
        throw new Error("Timed out waiting for "+description);};
    const labelFor=caption=>[...grid.querySelectorAll("label")].find(
        label=>label.querySelector(":scope > span")?.textContent===caption);
    const controlFor=caption=>labelFor(caption)?.querySelector("select,input");
    const setValue=async(caption,value)=>{const control=controlFor(caption);
        if(!control)throw new Error("Missing settings control: "+caption);
        const prototype=control instanceof HTMLSelectElement?HTMLSelectElement.prototype:HTMLInputElement.prototype;
        Object.getOwnPropertyDescriptor(prototype,"value").set.call(control,value);
        control.dispatchEvent(new Event(control instanceof HTMLSelectElement?"change":"input",{bubbles:true}));
        await frame();return controlFor(caption);};
    const captions=["Model","Reasoning","Access","Network","Approval","Style",
        "Approval reviewer","Permission profile","Service tier","Reasoning summary","Collaboration mode"];
    const labelsAssociated=captions.every(caption=>{const label=labelFor(caption);const control=controlFor(caption);
        return Boolean(label&&control&&label.control===control);});
    const modelDescription=controlFor("Model").querySelector('option[value="gpt-a"]')?.title;
    const profileDescription=controlFor("Permission profile").querySelector('option[value=":workspace"]')?.title;
    const approval=controlFor("Approval");
    const unknownApproval={value:approval.value,label:approval.selectedOptions[0]?.textContent};

    await setValue("Model","gpt-b");
    const unsupportedStyle={disabled:controlFor("Style").disabled,title:labelFor("Style").title};
    await setValue("Model","gpt-a");
    await setValue("Style","friendly");
    await setValue("Reasoning","low");
    await setValue("Approval","never");
    await setValue("Approval reviewer","auto_review");
    await setValue("Service tier","fast");
    await setValue("Reasoning summary","concise");
    await setValue("Collaboration mode","plan");
    await setValue("Access","danger-full-access");
    const fullAccessNetwork={value:controlFor("Network").value,disabled:controlFor("Network").disabled,
        title:labelFor("Network").title,color:getComputedStyle(controlFor("Network")).color,background:getComputedStyle(controlFor("Network")).backgroundColor};
    await setValue("Permission profile",":workspace");
    const profileSelected={value:controlFor("Permission profile").value,access:controlFor("Access").value,
        network:controlFor("Network").value};
    await setValue("Access","workspace-write");
    await setValue("Network","enabled");
    const changedText=document.querySelector(".additional-settings > button")?.textContent||"";

    profile.socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",method:"turn/completed",params:{
        threadId:"profile",turn:{id:"turn-79",status:"completed"}}}});
    await frame();
    const editor=document.querySelector(".composer textarea");
    Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,"value").set.call(editor,"settings DOM contract");
    editor.dispatchEvent(new Event("input",{bubbles:true}));await frame();
    const previous=profile.socket.sent.filter(message=>message.kind==="appserver"&&message.payload.method==="turn/start").length;
    editor.form.requestSubmit();
    await waitFor(()=>profile.socket.sent.filter(message=>message.kind==="appserver"&&
        message.payload.method==="turn/start").length===previous+1,"settings turn/start");
    const request=profile.socket.sent.filter(message=>message.kind==="appserver"&&message.payload.method==="turn/start").at(-1);
    return {labelsAssociated,modelDescription,profileDescription,unknownApproval,unsupportedStyle,
        fullAccessNetwork,profileSelected,changedText,params:request.payload.params};
})()`;

const workspaceDomContract = `(async()=>{
    const socket=globalThis.codexuiApplicationProfile.socket;
    const frame=()=>new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const notify=(method,params)=>socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",method,params}});
    const requests=()=>socket.sent.filter(message=>message.payload?.method==="thread/settings/update");
    const inputValue=(input,value)=>{Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,"value").set.call(input,value);
        input.dispatchEvent(new Event("input",{bubbles:true}));};
    const heading=()=>document.querySelector(".thread-workspace");
    notify("turn/started",{threadId:"profile",turn:{id:"workspace-active",status:"inProgress"}});await frame();
    const activeDisabled=heading().disabled;
    notify("turn/completed",{threadId:"profile",turn:{id:"workspace-active",status:"completed"}});
    notify("turn/completed",{threadId:"profile",turn:{id:"turn-79",status:"completed"}});
    notify("thread/status/changed",{threadId:"profile",status:{type:"idle"}});await frame();
    const initial=heading().textContent;
    const editor=document.querySelector(".composer textarea");
    Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,"value").set.call(editor,"retained workspace draft");
    editor.dispatchEvent(new Event("input",{bubbles:true}));await frame();
    heading().click();await frame();
    let dialog=document.querySelector(".new-thread-dialog");
    const singleWorkspaceField=!dialog?.textContent.includes("Current workspace")&&dialog?.textContent.includes("Proposed workspace")&&dialog?.querySelectorAll("input").length===1&&dialog?.querySelector("input").value===(initial==="Workspace not reported"?"":initial);
    [...dialog.querySelectorAll("button")].find(button=>button.textContent==="Browse app-server…")?.click();await frame();
    let picker=document.querySelector('dialog[aria-label="Select app-server workspace"]');
    const pickerSource=!!picker&&!picker.querySelector('option[value="local"]')&&!picker.textContent.includes("This computer")&&picker.querySelector("h2").textContent==="Select app-server workspace";
    const pickerFolders=picker?.querySelector('[role="listbox"][aria-label="App-server directories"]').textContent.includes("project")
        &&!picker?.querySelector('[role="listbox"][aria-label="App-server directories"]').textContent.includes("image.png");
    const selectedDirectory=picker.querySelector('input').value;
    [...picker.querySelectorAll('[role="option"]')].find(item=>item.dataset.fileName==="project").click();await frame();picker.querySelector('form').requestSubmit();await frame();
    const selectedFolder=dialog.querySelector('input:not([readonly])').value===(selectedDirectory.endsWith("/")?selectedDirectory.slice(0,-1):selectedDirectory)+"/project"&&requests().length===0;
    [...dialog.querySelectorAll("button")].find(button=>button.textContent==="Browse app-server…").click();await frame();picker=document.querySelector('dialog[aria-label="Select app-server workspace"]');
    const originalSend=socket.send.bind(socket),pendingReads=[];
    socket.send=data=>{const message=JSON.parse(data);if(message.payload?.method==="fs/readDirectory"){socket.sent.push(message);pendingReads.push(message.payload);}else originalSend(data);};
    inputValue(picker.querySelector("input"),"/obsolete-listing");await frame();
    [...picker.querySelectorAll("button")].find(button=>button.textContent==="Open directory").click();await frame();
    inputValue(picker.querySelector("input"),"/chosen-on-server");await frame();
    const manualPending=pendingReads.length===1&&!picker.querySelector('button[type="submit"]').disabled;
    picker.querySelector("form").requestSubmit();await frame();socket.send=originalSend;
    socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:pendingReads[0].id,result:{entries:[{fileName:"stale",isDirectory:true,isFile:false}]}}});await frame();
    const browsedOnly=dialog.querySelector('input:not([readonly])').value==="/chosen-on-server"&&requests().length===0;
    [...dialog.querySelectorAll("button")].find(button=>button.textContent==="Browse app-server…")?.click();await frame();
    picker=document.querySelector('dialog[aria-label="Select app-server workspace"]');
    picker.dispatchEvent(new Event("cancel",{cancelable:true}));await frame();
    const pickerCancelled=dialog.isConnected&&!document.querySelector('dialog[aria-label="Select app-server workspace"]');

    dialog?.dispatchEvent(new KeyboardEvent("keydown",{key:"Escape",bubbles:true}));await frame();
    const cancelled=requests().length===0&&!document.querySelector(".new-thread-dialog");
    heading().click();await frame();dialog=document.querySelector(".new-thread-dialog");
    inputValue(dialog.querySelector('input:not([readonly])'),"/remote/"+"long-directory-α/".repeat(30));await frame();
    dialog.querySelector("form").requestSubmit();await frame();
    const change=requests().at(-1);
    socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:change.payload.id,result:{}}});await frame();
    const pending=heading().disabled&&heading().textContent===initial&&heading().title.includes("pending");
    notify("thread/settings/updated",{threadId:"profile",threadSettings:{cwd:change.payload.params.cwd}});await frame();
    const confirmed=!heading().disabled&&heading().title.startsWith(change.payload.params.cwd)&&heading().scrollWidth>heading().clientWidth;
    notify("thread/started",{thread:{id:"workspace-other",projectId:"workspace-project",name:"Workspace B",cwd:"/other",status:{type:"idle"}}});await frame();
    const row=[...document.querySelectorAll('[role="treeitem"]')].find(row=>row.getAttribute("aria-label")?.includes("Workspace B"));
    row?.querySelector(".thread-menu-trigger")?.click();await frame();
    const menu=document.querySelector('[role="menu"]');
    [...menu.querySelectorAll("button")].find(button=>button.textContent==="Change workspace…")?.click();await frame();
    dialog=document.querySelector(".new-thread-dialog");
    const exactTarget=dialog?.textContent.includes("Thread: Workspace B");
    const roots=[...dialog.querySelectorAll("datalist option")].map(option=>option.value);
    const workspaceRoots=JSON.stringify(roots)===JSON.stringify(["/server/first","/server/second"]);
    inputValue(dialog.querySelector('input:not([readonly])'),roots[1]);await frame();
    const selectedRoot=dialog.querySelector('input:not([readonly])').value==="/server/second";
    inputValue(dialog.querySelector('input:not([readonly])'),"/other-proposed");await frame();
    dialog.querySelector("form").requestSubmit();await frame();
    const other=requests().at(-1);
    socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:other.payload.id,error:{code:-32000,message:"workspace denied"}}});await frame();
    const failure=document.querySelector('[role="alert"]')?.textContent.includes("workspace denied");
    const ownership=other.payload.params.threadId==="workspace-other"&&heading().title.startsWith(change.payload.params.cwd)
        &&editor.value==="retained workspace draft";
    row?.querySelector(".thread-menu-trigger")?.click();await frame();
    [...document.querySelectorAll('[role="menu"] button')].find(button=>button.textContent==="Fork with options…")?.click();await frame();
    const fork=document.querySelector(".new-thread-dialog");
    const forkRoots=JSON.stringify([...fork.querySelectorAll("datalist option")].map(option=>option.value))===JSON.stringify(roots);
    inputValue(fork.querySelector('input'),"/server/fork-manual");await frame();
    const forkManual=fork.querySelector('input').value==="/server/fork-manual";
    fork.dispatchEvent(new KeyboardEvent("keydown",{key:"Escape",bubbles:true}));await frame();
    const grid=document.querySelector(".settings-grid");
    const labels=[...grid.querySelectorAll(":scope > label")].map(label=>label.querySelector("span")?.textContent);
    const moved=labels[4]==="Collaboration mode"&&!labels.includes("Workspace")&&!document.querySelector(".workspace-breadcrumb")
        &&![...document.querySelectorAll(".additional-settings label")].some(label=>label.textContent.includes("Collaboration mode"));
    return {activeDisabled,singleWorkspaceField,cancelled,pending,confirmed,exactTarget,failure,ownership,moved,workspaceRoots,selectedRoot,forkRoots,forkManual,pickerSource,pickerFolders,selectedFolder,manualPending,browsedOnly,pickerCancelled};
})()`;

const attachmentDomContract = `(async()=>{
    const socket=globalThis.codexuiApplicationProfile.socket, fixture=globalThis.codexuiSelectionFixture;
    const frame=()=>new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));
    const waitFor=async(predicate,label)=>{for(let i=0;i<200;++i){if(predicate())return;await new Promise(done=>setTimeout(done,5));}throw new Error("Attachment check timed out: "+label);};
    const picker=()=>document.querySelector('dialog[aria-label="Attach files"]');
    const buttons=(root,text)=>[...root.querySelectorAll("button")].find(button=>button.textContent===text);
    const inputValue=(input,value)=>{Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,"value").set.call(input,value);input.dispatchEvent(new Event("input",{bubbles:true}));};
    const writes=()=>socket.sent.filter(message=>message.payload?.method==="fs/writeFile");
    const chips=()=>[...document.querySelectorAll('.composer-attachments button')];
    const open=async()=>{buttons(document.querySelector('.composer'),"Attach files").click();await waitFor(()=>picker()?.querySelector('[role="listbox"][aria-label="Files and directories"] [role="option"]'),"listing");await frame();};
    const server=async()=>{await open();inputValue(picker().querySelector('input'),fixture.serverDirectory);await frame();buttons(picker(),"Open directory").click();await frame();};
    const select=async(names)=>{const rows=[...picker().querySelectorAll('[role="option"]')].filter(row=>names.includes(row.dataset.fileName));
        for(const [index,row] of rows.entries()){row.dispatchEvent(new MouseEvent("click",{bubbles:true,ctrlKey:index>0}));await frame();}};
    const attach=async()=>{picker().querySelector('form').requestSubmit();await waitFor(()=>!picker(),"attachment admission");await frame();};
    const source=async(value)=>{const choice=picker().querySelector('header select');choice.value=value;choice.dispatchEvent(new Event("change",{bubbles:true}));await frame();};
    const removeAll=async()=>{while(chips().length){chips()[0].click();await frame();}};
    localStorage.setItem("codexui.fileSelection.singleClick","false");
    await server(); const serverView=picker().querySelector('[role="listbox"][aria-label="Files and directories"]');
    const geometry=serverView.getBoundingClientRect();
    const selectedFiles=fixture.attachments.map(file=>file.name);await select(selectedFiles);await frame();
    const remoteWriteCount=writes().length;await attach();
    const remoteFiles=chips().map(chip=>chip.textContent.replace(/ ×$/u,""));
    const remoteWithoutUpload=JSON.stringify(remoteFiles)===JSON.stringify(selectedFiles)&&writes().length===remoteWriteCount;
    await server();await select([selectedFiles[0]]);await frame();await attach();
    const remoteDeduplicated=chips().length===selectedFiles.length;
    await removeAll();
    await server();inputValue(picker().querySelector('input'),fixture.attachments[0].path);await frame();buttons(picker(),"Open directory").click();await frame();
    const typedFile=picker().querySelector('[role="listbox"][aria-label="Files and directories"]').querySelector('[role="option"][aria-selected="true"]')?.dataset.fileName===fixture.attachments[0].name;
    await attach();await removeAll();
    const file={kind:"file",name:fixture.local.name,getFile:async()=>new File([Uint8Array.from(atob(fixture.local.dataBase64),c=>c.charCodeAt(0))],fixture.local.name,{type:fixture.local.mimeType}),isSameEntry:async function(other){return this===other;}};
    const secondFile={...file,name:"second.png"};
    const nested={kind:"directory",name:"Nested",async *values(){yield file;}};
    const root={kind:"directory",name:"Granted local directory",async *values(){yield nested;yield file;yield secondFile;}};
    const originalChooser=window.showDirectoryPicker;
    window.showDirectoryPicker=async()=>root;
    await server();const view=picker().querySelector('[role="listbox"][aria-label="Files and directories"]');const beforeStyle=getComputedStyle(view).backgroundColor;
    await source("local");
    const sameView=picker().querySelector('[role="listbox"][aria-label="Files and directories"]')===view&&getComputedStyle(view).backgroundColor===beforeStyle;
    const localExplicit=picker().querySelector('header select').value==="local"&&picker().textContent.includes("Uploads remain in: "+fixture.serverDirectory)&&picker().querySelector('input').readOnly;
    await select(["Nested"]);await frame();picker().querySelector('[role="listbox"]').dispatchEvent(new KeyboardEvent("keydown",{key:"Enter",bubbles:true}));await frame();
    const descended=picker().querySelector('input').value.endsWith("/Nested");picker().querySelector('button[aria-label="Parent directory"]').click();await frame();
    const parent=picker().querySelector('input').value==="Granted local directory"&&picker().querySelector('button[aria-label="Parent directory"]').disabled;
    await select([file.name]);await frame();const previousWrites=writes().length;await attach();
    const upload=writes().at(-1).payload.params;
    const localBytes=writes().length===previousWrites+1&&upload.dataBase64===fixture.local.dataBase64&&upload.path.startsWith(fixture.serverDirectory+"/")&&upload.path.endsWith("-"+file.name);
    const localAdmitted=chips().length===1&&chips()[0].textContent===file.name+" ×";
    await server();await source("local");await select([file.name]);await frame();await attach();
    const localDeduplicated=chips().length===1&&writes().length===previousWrites+1;
    await open();buttons(picker(),"Cancel").click();await frame();const cancelRetains=chips().length===1&&!picker();
    await removeAll();
    const originalSend=socket.send.bind(socket);const deferred=[];
    socket.send=data=>{const message=JSON.parse(data);if(message.payload?.method==="fs/writeFile"){socket.sent.push(message);deferred.push(message.payload);}else originalSend(data);};
    await server();await source("local");await select([file.name]);await frame();picker().querySelector('form').requestSubmit();await waitFor(()=>deferred.length===1,"pending upload");
    const pendingBlocksAdmission=chips().length===0&&picker().querySelector('button[type="submit"]').disabled&&!picker().querySelector('header select').disabled;
    buttons(picker(),"Cancel").click();await frame();socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:deferred[0].id,result:{}}});await frame();
    const cancelledUpload=chips().length===0&&!picker();
    await server();await source("local");await select([file.name,secondFile.name]);await frame();picker().querySelector('form').requestSubmit();await waitFor(()=>deferred.length===2,"failed upload");
    socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:deferred[1].id,result:{}}});await waitFor(()=>deferred.length===3,"second batch upload");
    const atomicBatch=chips().length===0;
    socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:deferred[2].id,error:{code:-32000,message:"Upload denied"}}});await frame();
    const failedUpload=chips().length===0&&picker().querySelector('[role="alert"]').textContent.includes("Upload denied")&&!picker().querySelector('button[type="submit"]').disabled;
    buttons(picker(),"Cancel").click();await frame();socket.send=originalSend;
    window.showDirectoryPicker=async()=>({kind:"directory",name:"Too many files",async *values(){for(let i=0;i<17;++i)yield {...file,name:"limit-"+i+".png"};}});
    await server();await source("local");await select(Array.from({length:17},(_,i)=>"limit-"+i+".png"));await frame();const limitWrites=writes().length;
    picker().querySelector('form').requestSubmit();await frame();
    const limit=chips().length===0&&writes().length===limitWrites&&picker().querySelector('[role="alert"]').textContent.includes("at most 16");
    buttons(picker(),"Cancel").click();await frame();
    window.showDirectoryPicker=undefined;await open();await source("local");
    const unsupported=picker().querySelector('[role="alert"]').textContent.includes("requires HTTPS or localhost")&&picker().querySelector('header select').value==="server";
    buttons(picker(),"Cancel").click();await frame();window.showDirectoryPicker=originalChooser;
    await server();await select(selectedFiles);await frame();await attach();
    const editor=document.querySelector('.composer textarea');Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,"value").set.call(editor,"");editor.dispatchEvent(new Event("input",{bubbles:true}));await frame();
    socket.send=data=>{const message=JSON.parse(data);if(message.payload?.method==="turn/start"){socket.sent.push(message);}else originalSend(data);};
    const startCount=socket.sent.filter(message=>message.payload?.method==="turn/start").length;
    document.querySelector('.composer').requestSubmit();await frame();
    const sent=socket.sent.filter(message=>message.payload?.method==="turn/start").at(-1);
    const sentFiles=sent.payload.params.input;
    const exactInput=socket.sent.filter(message=>message.payload?.method==="turn/start").length===startCount+1
        &&sentFiles.some(item=>item.type==="localImage"&&item.path===fixture.attachments[0].path)
        &&sentFiles.some(item=>item.type==="localAudio"&&item.path===fixture.attachments.find(file=>file.mimeType.startsWith("audio/")).path)
        &&sentFiles[0].text.includes("file:///server-only/notes.txt")&&!JSON.stringify(sent).includes("dataBase64");
    const cleared=chips().length===0&&editor.value==="";
    socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:sent.payload.id,error:{code:-32000,message:"Attachment turn rejected"}}});await frame();
    const restore=[...document.querySelectorAll('button')].find(button=>button.textContent.includes("Restore"));
    restore?.click();await frame();
    const recovered=chips().length===fixture.attachments.length&&document.querySelector('.composer textarea').value==="";
    socket.send=originalSend;
    return {remoteWithoutUpload,remoteDeduplicated,typedFile,atomicBatch,limit,sameView,localExplicit,descended,parent,localBytes,localAdmitted,localDeduplicated,cancelRetains,pendingBlocksAdmission,cancelledUpload,failedUpload,unsupported,exactInput,cleared,recovered};
})()`;

const desktopBrowserContract = `(async()=>{
    const fixture=globalThis.codexuiSelectionFixture,oldEntries=fixture.entries;
    fixture.entries=[...oldEntries,{fileName:"document.pdf",isFile:true},{fileName:"space image.png",isFile:true},{fileName:".private.txt",isFile:true}];
    const frame=()=>new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));
    const picker=()=>document.querySelector('dialog[aria-label="Attach files"]');
    const button=(text,root=picker())=>[...root.querySelectorAll('button')].find(item=>item.textContent===text);
    const row=name=>[...picker().querySelectorAll('[role="option"]')].find(item=>item.dataset.fileName===name);
    const list=()=>picker().querySelector('[role="listbox"]');
    const selected=()=>[...picker().querySelectorAll('[role="option"][aria-selected="true"]')].map(item=>item.dataset.fileName);
    const click=async(name,options={})=>{row(name).dispatchEvent(new MouseEvent('click',{bubbles:true,...options}));await frame();};
    const key=async(key,options={})=>{list().dispatchEvent(new KeyboardEvent('keydown',{key,bubbles:true,...options}));await frame();};
    const menu=()=>picker().querySelector('.file-selection-menu .menu-popover');
    const open=async()=>{button('Attach files',document.querySelector('.composer')).click();await frame();
        const input=picker().querySelector('input');Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,'value').set.call(input,fixture.serverDirectory);input.dispatchEvent(new Event('input',{bubbles:true}));await frame();button('Open directory').click();await frame();};
    const preference=async(value)=>{const select=picker().querySelector('[aria-label="Item activation"]');select.value=value;select.dispatchEvent(new Event('change',{bubbles:true}));await frame();};
    const path=()=>picker().querySelector('input').value;
    await open();await preference('double');
    const names=[...list().querySelectorAll('[role="option"]')].map(item=>item.dataset.fileName);
    const sorted=names[0]==='..'&&names[1]==='project'&&!names.includes('.private.txt');
    const icons=[...list().querySelectorAll('svg.file-type-icon')];
    const typeIcons=icons.length===names.length&&row('project').querySelector('svg').dataset.kind==='folder'
        &&row('image.png').querySelector('svg').dataset.kind==='image'&&row('sound.mp3').querySelector('svg').dataset.kind==='audio'
        &&row('document.pdf').querySelector('svg text').textContent==='PDF';
    await click('project');const doubleSelects=path()===fixture.serverDirectory&&selected()[0]==='project';
    row('project').dispatchEvent(new MouseEvent('dblclick',{bubbles:true}));await frame();const doubleOpens=path()===fixture.serverDirectory+'/project';
    await click('..');await key('Enter');const parent=path()===fixture.serverDirectory;
    await preference('single');await click('project');const singleOpens=path()===fixture.serverDirectory+'/project';
    await click('..');const singleParent=path()===fixture.serverDirectory;
    button('Cancel').click();await frame();await open();const persisted=picker().querySelector('[aria-label="Item activation"]').value==='single';
    await preference('double');
    await click('image.png');await key('ArrowDown',{shiftKey:true});const range=selected().length===2&&selected().includes('image.png')&&selected().includes('notes.txt');
    await key('ArrowDown',{ctrlKey:true});const controlMoves=selected().length===2;
    await key(' ',{ctrlKey:true});const spaceToggles=selected().length===3;
    await click('space image.png');const focusId=list().getAttribute('aria-activedescendant');
    const spacedAccessible=focusId&&!focusId.includes(' ')&&document.getElementById(focusId)?.dataset.fileName==='space image.png';
    row('document.pdf').dispatchEvent(new MouseEvent('contextmenu',{bubbles:true,clientX:innerWidth-2,clientY:innerHeight-2}));await frame();
    const bounds=menu().getBoundingClientRect();const contextBounded=menu().matches(':popover-open')&&bounds.right<=innerWidth&&bounds.bottom<=innerHeight;
    const contextFocus=document.activeElement?.getAttribute('role')==='menuitem';
    button('Show hidden files',menu()).click();await frame();const hidden=!!row('.private.txt');
    const originalWrite=navigator.clipboard.writeText;let copied='';navigator.clipboard.writeText=async text=>{copied=text;};
    row('document.pdf').dispatchEvent(new MouseEvent('contextmenu',{bubbles:true,clientX:100,clientY:100}));await frame();button('Copy displayed path',menu()).click();await frame();
    navigator.clipboard.writeText=originalWrite;const copy=copied===fixture.serverDirectory+'/document.pdf';
    await key('ContextMenu');const keyboardMenu=menu().matches(':popover-open');
    fixture.entries=oldEntries;
    return {sorted,typeIcons,doubleSelects,doubleOpens,parent,singleOpens,singleParent,persisted,range,controlMoves,spaceToggles,spacedAccessible,contextBounded,contextFocus,hidden,copy,keyboardMenu};
})()`;

const fullTopBarMeasurement = `(()=>{
    const actions=document.querySelector(".top-actions");
    if(!actions.querySelector(".qualification-control")){
        const button=document.createElement("button");
        button.className="subtle-button qualification-control";
        button.textContent="Release control";
        actions.prepend(button);
    }
    const top=document.querySelector(".top-bar").getBoundingClientRect();
    const actionBounds=actions.getBoundingClientRect();
    const footer=document.querySelector(".status-bar").getBoundingClientRect();
    return {width:innerWidth,footerBottom:footer.bottom,viewportHeight:innerHeight,overflow:document.documentElement.scrollWidth-document.documentElement.clientWidth,
        top:{left:top.left,right:top.right,bottom:top.bottom,height:top.height},
        actions:{left:actionBounds.left,right:actionBounds.right,bottom:actionBounds.bottom},
        drawers:[...document.querySelectorAll(".responsive-pane-button")].map(button=>button.textContent.trim())};
})()`;

function assertTopBar(measurement, width) {
    assert.equal(measurement.width, width);
    assert(measurement.footerBottom <= measurement.viewportHeight + 0.5, "footer remains inside the responsive shell");
    assert.equal(measurement.overflow, 0, `${width}px layout must not overflow the document`);
    assert(measurement.top.left >= 0 && measurement.top.right <= width);
    assert(measurement.actions.left >= 0 && measurement.actions.right <= width);
    assert(measurement.actions.bottom <= measurement.top.bottom + 0.5);
}

await access(join(artifactDirectory, "index.html"), fsConstants.R_OK);
const executable = await chromeExecutable();
const headerContract = JSON.parse(await readFile(resolve(toolDirectory, "../../tests/fixtures/frontend-presentation.json"), "utf8")).cardHeader;
const navigationContract = JSON.parse(await readFile(resolve(toolDirectory, "../../tests/fixtures/conversation-navigation.json"), "utf8"));
const checkpointContract = JSON.parse(await readFile(resolve(toolDirectory, "../../tests/fixtures/checkpoint-navigation.json"), "utf8"));
const checkpointCheck = `(async()=>{
    const contract=${JSON.stringify(checkpointContract)},frame=()=>new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));
    const waitFor=async(predicate,label)=>{for(let attempt=0;attempt<300&&!predicate();++attempt){await new Promise(done=>setTimeout(done,5));}if(!predicate()){throw new Error('Checkpoint timeout: '+label);}};
    const socket=globalThis.codexuiApplicationProfile.socket,original=socket.send.bind(socket);
    const metadata={id:contract.threadId,name:'Checkpoint fixture',historyMode:'paginated',ephemeral:false,status:{type:'idle'},cwd:'/checkpoint'};
    const turns=contract.turns.map(turn=>({id:turn.id,status:'completed',items:turn.cards.map(item=>item.kind==='userMessage'
        ?{id:item.id,type:'userMessage',content:[{type:'text',text:item.text}]}
        :{id:item.id,type:'agentMessage',phase:item.phase,text:item.text,...(item.questionRequest?{delivery:'async',questions:item.questionRequest.questions.map(question=>({title:question.question,options:question.options.map(option=>option.label)}))}:{})})}));
    socket.send=data=>{const envelope=JSON.parse(data),request=envelope.payload;
        if(envelope.kind==='appserver'&&request?.params?.threadId===metadata.id){
            socket.sent.push(envelope);const result=request.method==='thread/resume'?{thread:metadata}
                :request.method==='thread/turns/list'?{data:turns.toReversed(),nextCursor:null}
                :{data:(turns.find(turn=>turn.id===request.params.turnId)?.items??[]).toReversed().map(item=>({turnId:request.params.turnId,item})),nextCursor:null};
            queueMicrotask(()=>socket.receive({kind:'appserver',payload:{jsonrpc:'2.0',id:request.id,result}}));
        }else{original(data);}};
    socket.receive({kind:'appserver',payload:{method:'thread/started',params:{thread:metadata}}});
    await waitFor(()=>[...document.querySelectorAll('.thread-row')].some(row=>row.textContent.includes(metadata.name)),'thread');
    [...document.querySelectorAll('.thread-row')].find(row=>row.textContent.includes(metadata.name)).click();
    await waitFor(()=>document.querySelectorAll('.turn-section').length===contract.turns.length,'fixture turns');await frame();
    const trigger=document.querySelector('.turn-outline > button'),menu=()=>document.querySelector('.turn-outline .menu-popover');
    const updates=document.querySelector('button[aria-label$="Codex update cards"]');
    if(updates.getAttribute('aria-pressed')!=='true'){updates.click();await frame();}
    const filters=[...document.querySelectorAll('.checkpoint-categories button')];
    const pressed=button=>button.getAttribute('aria-pressed')==='true';
    const width=trigger.getBoundingClientRect().width;
    const initialCards=[...document.querySelectorAll('.conversation-card')];
    let stableWidth=true, normalized=true;
    const open=async()=>{
        if(!menu().matches(':popover-open')){trigger.click();}
        await waitFor(()=>menu().querySelector('.turn-outline-count'),'loaded checkpoints');await frame();
    };
    const setScope=async (...values)=>{
        if(menu().matches(':popover-open')){menu().hidePopover();await frame();}
        for(const button of filters.filter(pressed)){button.click();await frame();}
        for(const button of filters){
            if(values.includes('all')||values.includes(button.value)){button.click();await frame();}
            stableWidth&&=trigger.getBoundingClientRect().width===width && trigger.scrollWidth<=trigger.clientWidth;
        }
        normalized&&=filters.every(button=>pressed(button)===values.includes(button.value))&&!menu().matches(':popover-open');
        await open();
    };
    const entries=()=>[...menu().querySelectorAll('button')].filter(button=>button.classList.contains('checkpoint-entry'));
    const key=id=>'item:'+contract.threadId.length+':'+contract.threadId+id.split('/').map(value=>value.length+':'+value).join('');
    const card=id=>[...document.querySelectorAll('.conversation-card')].find(card=>card.dataset.cardKey===key(id));
    const jump=async id=>{await open();const expected=key(id),entry=entries().find(button=>button.title.endsWith(contract.turns.flatMap(turn=>turn.cards.map(item=>({...item,turnId:turn.id}))).find(item=>item.turnId+'/'+item.id===id).text.trim()));
        if(!entry){throw new Error('Missing checkpoint '+id);}entry.click();await frame();return document.activeElement?.dataset.cardKey===expected;};
    const defaultAll=trigger.textContent==='All checkpoints'&&filters.length===6&&filters.every(button=>!pressed(button)&&button.offsetWidth>0)
        &&!menu().matches(':popover-open');let ordered=true;
    for(const [scope,expected] of Object.entries(contract.expected)){
        await setScope(scope);ordered&&=entries().length===expected.length;
        for(let index=0;index<expected.length;++index){const [turn,id]=expected[index].split('/'),item=contract.turns.find(value=>value.id===turn).cards.find(value=>value.id===id);ordered&&=entries()[index]?.title.endsWith(item.preview??item.questionRequest?.questions[0].question??item.text.trim().replace(/\\s+/gu,' '));}
    }
    await setScope();
    const emptySelection=menu().matches(':popover-open')&&trigger.textContent==='All checkpoints'&&entries().length===contract.expected.all.length
        &&!menu().querySelector('[aria-pressed]')&&[...document.querySelectorAll('.conversation-card')].every((card,index)=>initialCards[index]===card)
        &&initialCards.length===document.querySelectorAll('.conversation-card').length;
    await setScope('turns','answers');
    const mixed=trigger.textContent==='2 categories'&&entries().length===contract.expected.all.filter(id=>contract.expected.turns.includes(id)||contract.expected.answers.includes(id)).length;
    await setScope('all');
    const columnDetails=entries().map(entry=>({cells:[...entry.children].map(cell=>({text:cell.textContent,width:cell.getBoundingClientRect().width})),width:entry.getBoundingClientRect().width}));
    const columns=entries().every((entry,index)=>{
        const cells=entry.querySelectorAll(':scope > :is(span, strong)'),expected=contract.expected.all[index];
        const action=contract.actions[expected];
        return cells.length===3&&cells[1].textContent===action&&Number(getComputedStyle(cells[1]).fontWeight)>=700
            &&(Number(getComputedStyle(cells[0]).fontWeight)>=700)===(action==='Opening')
            &&cells[0].textContent===String(contract.turns.findIndex(turn=>turn.id===expected.split('/')[0])+1).padStart(2,'0')+' |'
            &&getComputedStyle(cells[2]).textAlign==='left'&&entry.getAttribute('aria-label')===entry.title
            &&cells[2].getBoundingClientRect().width>=entry.getBoundingClientRect().width/2;
    });
    const aligned=entries().every(entry=>Math.abs(entry.children[2].getBoundingClientRect().left-entries()[0].children[2].getBoundingClientRect().left)<=1);
    await setScope('questions');const questionEntry=entries()[0];questionEntry.click();await frame();
    const questionJump=document.activeElement?.dataset.cardKey===key('one/question');
    await setScope('all');const promptJump=await jump('one/opening');
    const next=document.querySelector('button[aria-label="Next checkpoint"]');next.click();await frame();
    const nextUpdate=document.activeElement?.dataset.cardKey===key('one/update');next.click();await frame();
    const nextFinal=document.activeElement?.dataset.cardKey===key('one/final');next.click();await frame();
    const nextSteering=document.activeElement?.dataset.cardKey===key('one/steer');
    const scroll=document.querySelector('.conversation-scroll'),offset=()=>card('one/steer').querySelector(':scope > header').getBoundingClientRect().top-scroll.getBoundingClientRect().top;
    const streamedItem={id:'stream',type:'agentMessage',phase:'commentary',text:'New update during detached reading'};
    turns[0].items.push(streamedItem);
    const before=offset();socket.receive({kind:'appserver',payload:{method:'item/completed',params:{threadId:metadata.id,turnId:'one',item:streamedItem}}});await frame();
    const streamingAnchor=Math.abs(offset()-before)<=1;
    await jump('one/opening');card('one/opening').querySelector('[aria-label="Collapse card"]').click();await frame();
    const folded=card('one/opening').classList.contains('collapsed');await jump('one/steer');
    const expandsParent=folded&&!card('one/opening').classList.contains('collapsed')&&document.activeElement?.dataset.cardKey===key('one/steer');
    updates.click();await frame();await setScope('updates');
    const hidden=entries().length===0,reveal=[...menu().querySelectorAll('button')].find(button=>button.textContent.includes('Show updates'));
    const explicitReveal=hidden&&Boolean(reveal);reveal?.click();await frame();await open();
    const revealed=updates.getAttribute('aria-pressed')==='true'&&entries().length===4;
    await setScope('steering');const retainedFilter=trigger.textContent==='Your steering'&&entries().length===2;
    await setScope('all');menu().hidePopover();
    globalThis.codexuiCheckpointFixtureSend=socket.send;
    const hiddenThread={...metadata,id:metadata.id+'-hidden',name:'Only hidden checkpoints'};
    socket.send=data=>{const envelope=JSON.parse(data),request=envelope.payload;
        if(envelope.kind==='appserver'&&request?.params?.threadId===hiddenThread.id){
            socket.sent.push(envelope);const result=request.method==='thread/resume'?{thread:hiddenThread}
                :request.method==='thread/turns/list'?{data:[{id:'hidden',status:'completed'}],nextCursor:null}
                :{data:[{turnId:'hidden',item:{id:'update',type:'agentMessage',phase:'commentary',text:'The only update'}}],nextCursor:null};
            queueMicrotask(()=>socket.receive({kind:'appserver',payload:{jsonrpc:'2.0',id:request.id,result}}));
        }else{original(data);}};
    socket.receive({kind:'appserver',payload:{method:'thread/started',params:{thread:hiddenThread}}});
    await waitFor(()=>[...document.querySelectorAll('.thread-row')].some(row=>row.textContent.includes(hiddenThread.name)),'hidden-only thread');
    [...document.querySelectorAll('.thread-row')].find(row=>row.textContent.includes(hiddenThread.name)).click();
    await waitFor(()=>document.querySelector('.conversation-scroll').textContent.includes('The only update'),'hidden-only loaded');
    updates.click();await frame();const hiddenTrigger=document.querySelector('.turn-outline > button');
    const hiddenOnlySelector=!hiddenTrigger.disabled;hiddenTrigger.click();
    await waitFor(()=>document.querySelector('.turn-outline-count'),'hidden-only reveal');
    const hiddenOnlyReveal=[...document.querySelectorAll('.turn-outline .menu-popover button')].some(button=>button.textContent.includes('Show updates'));
    document.querySelector('.turn-outline .menu-popover').hidePopover();updates.click();await frame();socket.send=original;
    return {emptySelection,mixed,defaultAll,normalized,stableWidth,ordered,columns:columns||JSON.stringify(columnDetails),aligned,questionJump,promptJump,nextUpdate,nextFinal,nextSteering,streamingAnchor,expandsParent,explicitReveal,revealed,retainedFilter,hiddenOnlySelector,hiddenOnlyReveal};
})()`;
const navigationCheck = `(async()=>{
    const contract=${JSON.stringify(navigationContract)};
    const frame=()=>new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));
    const waitFor=async(predicate,label)=>{for(let attempt=0;attempt<300;++attempt){
        if(predicate()){return;}await new Promise(done=>setTimeout(done,5));}throw new Error("Navigation timeout: "+label);};
    document.querySelector('[aria-label="Dismiss notice"]')?.click();await frame();
    const socket=globalThis.codexuiApplicationProfile.socket,original=socket.send.bind(socket);
    const metadata={id:contract.threadId,name:"History navigation fixture",historyMode:"paginated",ephemeral:false,status:{type:"idle"}};
    const turns=contract.turns.map(turn=>({id:turn.id,status:"completed",items:[
        ...(turn.prompt===null?[]:[{id:"opening",type:"userMessage",content:[{type:"text",text:turn.prompt}]}]),
        {id:turn.prompt===null?"opening":"answer",type:"agentMessage",phase:"final_answer",text:turn.prompt===null?"Automatic turn":"Long answer paragraph.\\n\\n".repeat(35)},
        ...(turn.steering?[{id:"steering",type:"userMessage",content:[{type:"text",text:turn.steering}]}]:[])]}));
    const earlier={id:"earlier",status:"completed",items:[{id:"opening",type:"userMessage",content:[{type:"text",text:"An earlier prompt"}]}]};
    const oldest={id:"oldest",status:"completed",items:[{id:"opening",type:"userMessage",content:[{type:"text",text:"The very first prompt"}]}]};
    let pages=0;
    socket.send=data=>{const envelope=JSON.parse(data),request=envelope.payload;
        if(envelope.kind==="appserver"&&request?.params?.threadId===metadata.id){
            socket.sent.push(envelope);
            const paging=request.method==="thread/turns/list"&&Boolean(request.params.cursor);
            const atBeginning=request.params.cursor==="oldest";
            if(paging){++pages;}
            const result=request.method==="thread/resume"?{thread:metadata}
                :request.method==="thread/turns/list"?{data:paging?(atBeginning?[oldest]:[earlier]):turns.toReversed(),nextCursor:atBeginning?null:paging?"oldest":"older"}
                :{data:([oldest,earlier,...turns].find(turn=>turn.id===request.params.turnId)?.items??[]).toReversed()
                    .map(item=>({turnId:request.params.turnId,item})),nextCursor:null};
            queueMicrotask(()=>socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:request.id,result}}));
        }else{original(data);}};
    socket.receive({kind:"appserver",payload:{method:"thread/started",params:{thread:metadata}}});
    await waitFor(()=>[...document.querySelectorAll(".thread-row")].some(row=>row.textContent.includes(metadata.name)),"thread row");
    [...document.querySelectorAll(".thread-row")].find(row=>row.textContent.includes(metadata.name)).click();
    await waitFor(()=>document.querySelectorAll(".turn-section").length===4,"four loaded turns");await frame();
    const scroll=document.querySelector(".conversation-scroll");
    const navigation=document.querySelector(".turn-navigation"),previous=navigation.querySelector('button[aria-label^="Previous checkpoint;"]');
    const firstButton=navigation.querySelector('button[aria-label^="First turn;"]');
    const next=navigation.querySelector('button[aria-label="Next checkpoint"]'),latest=navigation.querySelector(".conversation-latest");
    const trigger=navigation.querySelector(".turn-outline > button");
    const menu=()=>navigation.querySelector(".menu-popover");
    document.querySelector('.checkpoint-categories button[value=turns]').click();await frame();
    const entries=()=>[...menu().querySelectorAll(".checkpoint-entry")];
    const open=async()=>{trigger.click();await waitFor(()=>menu().matches(":popover-open")&&entries().length>=4,"outline");await frame();};
    const jump=async index=>{await open();entries()[index].click();await frame();};
    const activeKey=()=>document.activeElement?.dataset.cardKey;
    const card=key=>[...scroll.querySelectorAll(".conversation-card")].find(element=>element.dataset.cardKey===key);
    const headerTop=key=>card(key).querySelector(":scope > header").getBoundingClientRect().top-scroll.getBoundingClientRect().top;
    const heading=document.querySelector(".conversation-heading"),height=heading.getBoundingClientRect().height;
    const presentation=document.querySelector('.conversation-view-controls > button'),presentationLeft=presentation.getBoundingClientRect().left;
    const sameRow=Math.abs(previous.getBoundingClientRect().top-document.querySelector(".thread-workspace-copy").getBoundingClientRect().top)<=1
        &&presentation.getBoundingClientRect().bottom<=previous.getBoundingClientRect().top;
    const latestInitiallyDisabled=getComputedStyle(latest).visibility==="visible"&&latest.disabled;
    await jump(0);const first=activeKey();
    const firstAvailableForEarlierHistory=getComputedStyle(firstButton).visibility==="visible"&&!firstButton.disabled;
    next.click();await frame();const second=activeKey();
    scroll.scrollTop+=90;scroll.dispatchEvent(new Event("scroll",{bubbles:true}));await frame();
    previous.click();await frame();const currentOpeningFirst=activeKey()===second;
    previous.click();await frame();const repeatedUp=activeKey()===first;
    await jump(3);const last=activeKey(),clamped=scroll.scrollHeight-scroll.scrollTop-scroll.clientHeight<=1;
    const before=headerTop(last),visibleAtClamp=before>1;
    socket.receive({kind:"appserver",payload:{method:"item/completed",params:{threadId:metadata.id,turnId:"last",
        item:{id:"stream",type:"agentMessage",phase:"final_answer",text:"Streaming after the jump.\\n\\n".repeat(30)}}}});
    await frame();
    const streamingAnchor=Math.abs(headerTop(last)-before)<=1&&getComputedStyle(latest).visibility==="visible"&&!latest.disabled;
    previous.click();await frame();const third=activeKey();previous.click();await frame();
    const clampedUp=third!==last&&activeKey()===second;
    await open();
    const honestCount=menu().textContent.includes("4 loaded")&&!menu().textContent.includes(" of ");
    const loadFirst=menu().querySelector(":scope > button").textContent.includes("Load earlier");
    const selected=menu().querySelector('[aria-current="true"]');
    const selectedFocused=selected===document.activeElement;
    menu().dispatchEvent(new KeyboardEvent("keydown",{key:"ArrowDown",bubbles:true,cancelable:true}));
    const arrowFocus=document.activeElement!==selected;
    menu().hidePopover();await frame();
    await jump(3);const beforePaging=headerTop(last);
    await open();menu().querySelector(":scope > button").click();
    await waitFor(()=>document.querySelectorAll(".turn-section").length===5,"earlier page");await frame();
    const pagingAnchor=Math.abs(headerTop(last)-beforePaging)<=1;
    const previousBeforeFirst=previous.getBoundingClientRect().left;
    firstButton.click();
    await waitFor(()=>document.querySelectorAll(".turn-section").length===6,"First loads through the beginning");await frame();
    const firstLoadsHistory=pages===2&&document.activeElement?.textContent.includes("The very first prompt")
        &&getComputedStyle(latest).visibility==="visible"&&!latest.disabled;
    const oldestKey=activeKey();
    const firstDisabledAtBeginning=getComputedStyle(firstButton).visibility==="visible"&&firstButton.disabled;
    const firstRetainsHeaderSlot=previous.getBoundingClientRect().left===previousBeforeFirst;
    scroll.scrollTop+=90;scroll.dispatchEvent(new Event("scroll",{bubbles:true}));await frame();
    const firstEnabledAfterScrolling=getComputedStyle(firstButton).visibility==="visible"&&!firstButton.disabled;
    firstButton.focus();firstButton.click();await frame();
    const firstDirectJumpKeepsFocus=getComputedStyle(firstButton).visibility==="visible"&&firstButton.disabled&&activeKey()===oldestKey;
    scroll.scrollTop+=90;scroll.dispatchEvent(new Event("scroll",{bubbles:true}));await frame();
    scroll.scrollTop=0;scroll.dispatchEvent(new Event("scroll",{bubbles:true}));await frame();
    const firstDisabledAfterManualTop=getComputedStyle(firstButton).visibility==="visible"&&firstButton.disabled;
    scroll.scrollTop=4;scroll.dispatchEvent(new Event("scroll",{bubbles:true}));await frame();
    const firstStaysDisabledInTopPadding=getComputedStyle(firstButton).visibility==="visible"&&firstButton.disabled;
    await jump(5);
    const stableHeader=Math.abs(heading.getBoundingClientRect().height-height)<=1
        &&Math.abs(presentation.getBoundingClientRect().left-presentationLeft)<=1;
    await open();const lastEntry=entries().at(-1);lastEntry.focus();
    menu().dispatchEvent(new KeyboardEvent("keydown",{key:"Enter",bubbles:true}));lastEntry.click();await frame();
    const fallbackSelected=activeKey()===last;
    latest.click();await frame();
    const followingResumed=getComputedStyle(latest).visibility==="visible"&&latest.disabled&&scroll.scrollHeight-scroll.scrollTop-scroll.clientHeight<=1;
    const textarea=document.querySelector('textarea[aria-label="Message Codex"]');textarea.focus();
    const position=scroll.scrollTop;textarea.dispatchEvent(new KeyboardEvent("keydown",{key:"ArrowUp",altKey:true,bubbles:true}));
    const composerIsolated=scroll.scrollTop===position&&document.activeElement===textarea;
    for(let index=0;index<90;++index){
        const turn={id:"later-"+index,status:"completed",items:[
            {id:"opening",type:"userMessage",content:[{type:"text",text:"Later prompt "+index}]},
            {id:"answer",type:"agentMessage",phase:"final_answer",text:"Later answer "+index}]};
        turns.push(turn);
        socket.receive({kind:"appserver",payload:{method:"turn/started",params:{threadId:metadata.id,turn:{id:turn.id,status:"completed"}}}});
        for(const item of turn.items){socket.receive({kind:"appserver",payload:{method:"item/completed",params:{threadId:metadata.id,turnId:turn.id,item}}});}
    }
    await frame();
    const earlierOutsideWindow=!card(first);
    await jump(2);
    const olderLoadedReachable=earlierOutsideWindow&&activeKey()===first;
    const opening=card(first),fold=opening.querySelector('[aria-label="Collapse card"]');fold.click();await frame();
    next.click();await frame();previous.click();await frame();
    const foldedPreserved=activeKey()===first&&card(first).classList.contains("collapsed");
    card(first).querySelector('[aria-label="Expand card"]').click();await frame();
    await open();
    const bounds=menu().getBoundingClientRect();
    const boundedOutline=bounds.height<=innerHeight*0.6+1&&bounds.top>=0&&bounds.bottom<=innerHeight
        &&menu().scrollHeight>menu().clientHeight;
    entries().at(-1).focus();await frame();
    menu().dispatchEvent(new KeyboardEvent("keydown",{key:"Home",bubbles:true,cancelable:true}));await frame();
    const topPromptReachable=document.activeElement===entries()[0]&&entries()[0].getBoundingClientRect().top>=bounds.top;
    menu().scrollTop=menu().scrollHeight;
    menu().scrollBy({top:-menu().scrollHeight,behavior:"instant"});await frame();
    const scrollReachesTop=menu().scrollTop===0&&entries()[0].getBoundingClientRect().top>=bounds.top;
    socket.send=original;
    return {sameRow,latestInitiallyDisabled,currentOpeningFirst,repeatedUp,clamped,visibleAtClamp,streamingAnchor,clampedUp,
        honestCount,loadFirst,selectedFocused,arrowFocus,pages,pagingAnchor,stableHeader,fallbackSelected,followingResumed,composerIsolated,
        olderLoadedReachable,foldedPreserved,firstLoadsHistory,boundedOutline,topPromptReachable,scrollReachesTop,
        firstAvailableForEarlierHistory,firstDisabledAtBeginning,firstRetainsHeaderSlot,firstEnabledAfterScrolling,firstDisabledAfterManualTop,firstStaysDisabledInTopPadding,firstDirectJumpKeepsFocus};
})()`;
const turnRemovalCheck = `(async()=>{
    const geometry=${JSON.stringify(headerContract)};
    const frame=()=>new Promise(complete=>requestAnimationFrame(()=>requestAnimationFrame(()=>complete())));
    const waitFor=async(predicate,description)=>{for(let attempt=0;attempt<200;++attempt){
        if(predicate())return;await new Promise(complete=>setTimeout(complete,5));}throw new Error("Timed out waiting for "+description);};
    const socket=globalThis.codexuiApplicationProfile.socket;
    const original=socket.send.bind(socket);
    const metadata={id:"removal-ui",name:"Removal fixture",historyMode:"paginated",ephemeral:false,status:{type:"idle"}};
    let turns=[1,2,3].map(index=>({id:"removal-"+index,status:"completed",startedAt:1792861806,completedAt:1792861906,durationMs:100000,items:[
        {id:"prompt-"+index,type:"userMessage",content:[{type:"text",text:("Turn "+index+" **prompt**\\n\\n").repeat(12)}]},
        {id:"answer-"+index,type:"agentMessage",phase:index===1?"partial_answer":"commentary",text:"Retained answer "+index},
        ...(index===2?[{id:"steer",type:"userMessage",content:[{type:"text",text:"Steering"}]}]:[]),
        ...(index===3?[{id:"cmd",type:"commandExecution",status:"completed",command:"true",aggregatedOutput:"done",durationMs:1234}]:[])]}));
    const reply=(request,result)=>socket.receive({kind:"appserver",payload:{jsonrpc:"2.0",id:request.id,result}});
    socket.send=data=>{const envelope=JSON.parse(data),request=envelope.payload;
        if(envelope.kind==="appserver"&&request?.params?.threadId===metadata.id){
            socket.sent.push(envelope);
            if(request.method==="thread/revert")return;
            const result=request.method==="thread/resume"?{thread:metadata}
                :request.method==="thread/turns/list"?{data:turns.toReversed(),nextCursor:null}
                :{data:(turns.find(turn=>turn.id===request.params.turnId)?.items??[]).toReversed()
                    .map(item=>({turnId:request.params.turnId,startedAtMs:1792861806123,completedAtMs:1792861806456,item})),nextCursor:null};
            queueMicrotask(()=>reply(request,result));
        }else original(data);};
    socket.receive({kind:"appserver",payload:{method:"thread/started",params:{thread:metadata}}});
    await waitFor(()=>[...document.querySelectorAll(".thread-row")].some(row=>row.textContent.includes(metadata.name)),"removal thread");
    [...document.querySelectorAll(".thread-row")].find(row=>row.textContent.includes(metadata.name)).click();
    await waitFor(()=>document.querySelectorAll('button[aria-label="Turn actions"]').length===3,"three turn action controls");
    await frame();
    const controls=()=>[...document.querySelectorAll('button[aria-label="Turn actions"]')];
    const requests=()=>socket.sent.filter(envelope=>envelope.kind==="appserver"&&envelope.payload.method==="thread/revert");
    const scroller=document.querySelector(".conversation-scroll");
    scroller.scrollTop=20;scroller.dispatchEvent(new Event("scroll"));await frame();
    const headerCards=[...document.querySelectorAll(".conversation-card")];
    const metrics=headerCards.map(card=>{
        const header=card.querySelector(":scope > header"),time=header.querySelector(".card-timing"),copy=header.querySelector(".card-copy-button");
        const bounds=card.getBoundingClientRect(),timeRect=time.getBoundingClientRect();
        const title=header.querySelector(".card-heading"),phase=title.querySelector(".card-phase");
        return {timeRight:Math.round((bounds.right-timeRect.right-(header.querySelector('button[aria-haspopup="menu"]')?geometry.controlWidth:0))*100)/100,copyRight:Math.round((bounds.right-copy.getBoundingClientRect().right)*100)/100,
            startsOnly:time.textContent.startsWith("2026-10-24 ")&&!/[–·]/.test(time.textContent),
            leftGroup:!phase||phase.getBoundingClientRect().right<=timeRect.left+.5,
            singleRow:header.getBoundingClientRect().height===geometry.controlHeight,
            buttons:parseFloat(getComputedStyle(header.querySelector(".card-meta")).columnGap)===geometry.gap&&[...header.querySelectorAll(".card-meta button")].every(button=>{const rect=button.getBoundingClientRect(),icon=button.querySelector("svg"),ink=icon?.getBoundingClientRect();return rect.width===geometry.controlWidth&&rect.height===geometry.controlHeight&&(!ink||ink.width===geometry.iconSize&&ink.height===geometry.iconSize);})};
    });
    const headerLayout={aligned:metrics.every(row=>row.timeRight===metrics[0].timeRight&&row.copyRight===metrics[0].copyRight),
        startsOnly:metrics.every(row=>row.startsOnly),leftGroup:metrics.every(row=>row.leftGroup),singleRow:metrics.every(row=>row.singleRow),buttons:metrics.every(row=>row.buttons)};
    if(!Object.values(headerLayout).every(Boolean))throw new Error("Header layout: "+JSON.stringify({headerLayout,metrics}));
    const first=document.querySelector(".conversation-card");
    const anchorTop=first.getBoundingClientRect().top;
    const header=first.querySelector("header"),before=header.getBoundingClientRect().toJSON();
    controls()[2].click();await frame();
    const after=header.getBoundingClientRect().toJSON();
    const geometryStable=JSON.stringify(before)===JSON.stringify(after);
    const menuItem=()=>[...document.querySelectorAll('[role="menuitem"]')].find(button=>button.textContent.includes("Remove this turn"));
    const dialogButton=text=>[...document.querySelectorAll("dialog button")].find(button=>button.textContent===text);
    menuItem().click();await frame();
    const cancelDefault=document.activeElement?.textContent==="Cancel";
    const confirmationText=document.querySelector("dialog").textContent;
    dialogButton("Cancel").click();await frame();
    const cancelledRequests=requests().length;
    controls()[2].click();await frame();menuItem().click();await frame();
    socket.receive({kind:"bridge.controller",controllerConnectionId:"other"});await frame();
    const lostAuthorityDisabled=dialogButton("Remove turns").disabled;
    dialogButton("Cancel").click();socket.receive({kind:"bridge.controller",controllerConnectionId:"profile"});await frame();
    controls()[2].click();await frame();menuItem().click();await frame();
    dialogButton("Remove turns").click();await frame();
    const request=requests().at(-1).payload;
    turns=turns.slice(0,2);
    reply(request,{thread:{...metadata,turns:[]},turnsBackwardsCursor:"0",itemsBackwardsCursor:"0"});
    socket.receive({kind:"appserver",payload:{method:"thread/reverted",params:{threadId:metadata.id}}});
    await waitFor(()=>controls().length===2,"retained turn controls");await frame();
    const result={headerLayout,geometryStable,cancelDefault,cancelledRequests,lostAuthorityDisabled,requests:requests().length,
        parameters:request.params,retainedTurns:controls().length,
        anchorOffsetDelta:Math.abs(first.getBoundingClientRect().top-anchorTop),
        confirmationScope:confirmationText.includes("File changes and commands already performed will not be undone.")};
    socket.send=original;
    return result;
})()`;

async function checkHistoryNavigation(devTools) {
    const navigation = await devTools.evaluate(navigationCheck);
    for (const [name, value] of Object.entries(navigation)) {
        assert.equal(value, name === "pages" ? 2 : true, `Thread navigation: ${name}`);
    }
    return navigation;
}

async function checkNavigationHeader(devTools) {
    await devTools.evaluate(`document.querySelector('.turn-outline .menu-popover:popover-open')?.hidePopover()`);
    await devTools.evaluate(`document.querySelector('.checkpoint-categories button:last-child').focus()`);
    await devTools.call("Input.dispatchKeyEvent", {type: "keyDown", key: "Tab", windowsVirtualKeyCode: 9});
    await devTools.call("Input.dispatchKeyEvent", {type: "keyUp", key: "Tab", windowsVirtualKeyCode: 9});
    const headerKeyboardOrder = await devTools.evaluate(`document.activeElement === document.querySelector('.conversation-view-controls button')`);
    assert.equal(headerKeyboardOrder, true, "Tab proceeds from checkpoint filters to the adjacent visibility controls");
    await devTools.evaluate(`(async()=>{const socket=globalThis.codexuiApplicationProfile.socket,threadId=socket.sent.filter(message=>message.payload?.method==='thread/resume').at(-1).payload.params.threadId;socket.receive({kind:'appserver',payload:{method:'thread/name/updated',params:{threadId,threadName:'A long thread name that must yield space to navigation and workspace Copy '.repeat(6)}}});await new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));})()`);
    const navigationGeometry = [];
    for (const deviceScaleFactor of [1, 1.25, 1.5, 2]) {
        for (const width of [1280, 760, 521, 360, 320]) {
            await devTools.call("Emulation.setDeviceMetricsOverride", {width, height: 900, deviceScaleFactor, mobile: false});
            await devTools.evaluate(`new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)))`);
            const geometry = await devTools.evaluate(`(()=>{
                const rect=selector=>document.querySelector(selector).getBoundingClientRect();
                const row=rect('.thread-heading-context'), title=rect('.thread-heading-context h1'), status=rect('.conversation-state');
                const workspace=rect('.thread-workspace'), facts=rect('.conversation-facts'), copy=rect('.thread-workspace-copy');
                const filters=[...document.querySelectorAll('.checkpoint-categories button')].map(button=>button.getBoundingClientRect());
                const buttons=[...document.querySelectorAll('.turn-navigation button')].filter(button=>!button.closest('.menu-popover'));
                const nav=buttons.map(button=>button.getBoundingClientRect());
                const ordered=items=>items.every((item,i)=>item.width>=24 && item.left>=row.left-1 && item.right<=row.right+1
                    && Math.abs(item.top-items[0].top)<=1 && (!i||items[i-1].right<=item.left));
                const visibility=rect('.conversation-view-controls button'), label=rect('.conversation-heading > .eyebrow');
                const wrapped=Math.abs(filters[0].top-visibility.top)>1;
                return {overflow:document.documentElement.scrollWidth-innerWidth, labelClear:label.bottom<=title.top+1 && (label.bottom<=filters[0].top || label.right<=filters[0].left),
                    titleVisible:title.width>=16 && title.right<=status.left && Math.abs(title.top+title.height/2-status.top-status.height/2)<=1,
                    workspaceBelowTitle:workspace.top>=title.bottom && Math.abs(workspace.left-title.left)<=1,
                    controlsAboveMetadata:row.bottom<=Math.min(workspace.top,facts.top) && Math.max(visibility.bottom,filters[0].bottom)<=row.top,
                    categories:filters.length===6 && ordered(filters) && filters.every((item,i)=>item.width===visibility.width
                        && item.height===visibility.height && (!i||item.left===filters[i-1].right)),
                    turnsBeforeThreadEnds:buttons.map(button=>button.textContent).join('|')==='↑|Turn openings|↓|↥|↧|' && ordered(nav),
                    copyAfterNavigation:copy.left>nav[4].right && Math.abs(copy.right-row.right)<=1,
                    groupGap:nav[3].left-nav[2].right===8,
                    adapted:wrapped ? filters[0].bottom<=visibility.top || filters[0].top>=visibility.bottom : visibility.left-filters.at(-1).right===8,
                    inline:status.right<nav[0].left && Math.abs(title.top+title.height/2-nav[0].top-nav[0].height/2)<=1,
                    wrapped};
            })()`);
            navigationGeometry.push({width, deviceScaleFactor, ...geometry});
            assert.deepEqual(geometry, {overflow: 0, labelClear: true, titleVisible: true, workspaceBelowTitle: true,
                controlsAboveMetadata: true, categories: true, turnsBeforeThreadEnds: true, copyAfterNavigation: true, groupGap: true,
                adapted: true, inline: width > 360, wrapped: width === 320 || width === 521}, `Navigation header at ${width}px, DPR ${deviceScaleFactor}`);
            if (process.env.CODEXUI_TEST_EVIDENCE_DIR && [1280, 320].includes(width)) {
                const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
                await writeFile(join(process.env.CODEXUI_TEST_EVIDENCE_DIR, `browser-checkpoints-${deviceScaleFactor}-${width}.png`), Buffer.from(screenshot.data, "base64"));
            }
        }
    }
    await devTools.call("Emulation.setTouchEmulationEnabled", {enabled: true, maxTouchPoints: 1});
    await waitUntil(devTools, `matchMedia('(pointer: coarse)').matches`, "touch navigation");
    let touchNavigation;
    for (const font of ["", "DejaVu Sans", "monospace"]) {
        await devTools.evaluate(`(()=>{const group=document.querySelector('.conversation-heading');group.style.fontFamily=${JSON.stringify(font)};})()`);
        const {diagnostics, ...measurement} = await devTools.evaluate(`(async()=>{
            const group=document.querySelector('.conversation-heading');
            const buttons=[...group.querySelectorAll('.checkpoint-categories button, .conversation-view-controls button, .turn-navigation button')].filter(button=>!button.closest('.menu-popover'));
            const bounds=()=>group.getBoundingClientRect();
            const height=bounds().height;
            const frame=()=>new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));
            const focus=async button=>{
                button.focus();
                await frame();
                return document.activeElement===button;
            };
            const lastReachable=await focus(buttons.filter(button=>!button.disabled).at(-1));
            const firstReachable=await focus(buttons[0]);
            const dock=document.querySelector('.composer-dock').getBoundingClientRect();
            const prompt=document.querySelector('.composer textarea').getBoundingClientRect();
            const uncovered=buttons.every(button=>{
                const rect=button.getBoundingClientRect();
                const hit=document.elementFromPoint(rect.left+rect.width/2,rect.top+rect.height/2);
                return button.contains(hit);
            });
            return {diagnostics:JSON.stringify({height,dock:dock.top,bottom:bounds().bottom,promptBottom:prompt.bottom}),
                lastReachable,firstReachable,sameHeight:bounds().height===height,uncovered,
                contained:buttons.every(button=>{const rect=button.getBoundingClientRect();return rect.left>=0&&rect.right<=innerWidth;}),
                endpointsTogether:buttons.slice(-3).every(button=>button.getBoundingClientRect().top===buttons.at(-1).getBoundingClientRect().top),
                hitTargets:buttons.every(button=>button.getBoundingClientRect().width>=44&&button.getBoundingClientRect().height>=44),
                readingSpace:dock.top>bounds().bottom+44,promptVisible:prompt.bottom<=dock.bottom};
        })()`);
        assert.deepEqual(measurement, {lastReachable: true, firstReachable: true, sameHeight: true, uncovered: true,
            contained: true, endpointsTogether: true, hitTargets: true, readingSpace: true, promptVisible: true}, `${font}: ${diagnostics}`);
        touchNavigation = measurement;
    }
    await devTools.evaluate(`document.querySelector('.conversation-heading').style.fontFamily=''`);
    if (process.env.CODEXUI_TEST_EVIDENCE_DIR) {
        const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
        await writeFile(join(process.env.CODEXUI_TEST_EVIDENCE_DIR, "browser-checkpoints-touch.png"), Buffer.from(screenshot.data, "base64"));
    }
    await devTools.call("Emulation.setTouchEmulationEnabled", {enabled: false});
    await setWidth(devTools, 1280);
    return {headerKeyboardOrder, navigationGeometry, touchNavigation};
}

async function checkCategoryKeyboard(devTools) {
    const selector = ".checkpoint-categories button[value=turns]";
    await devTools.evaluate(`document.querySelector('${selector}').focus()`);
    for (const pressed of ["true", "false"]) {
        for (const type of ["keyDown", "keyUp"]) {
            await devTools.call("Input.dispatchKeyEvent", {type, key: " ", code: "Space", windowsVirtualKeyCode: 32});
        }
        assert.equal(await devTools.evaluate(`document.activeElement===document.querySelector('${selector}')
            && document.activeElement.getAttribute('aria-pressed')==='${pressed}'
            && !document.querySelector('.turn-outline .menu-popover:popover-open')
            && document.querySelector('.turn-outline > button').textContent==='${pressed === "true" ? "Turn openings" : "All checkpoints"}'`),
            true, "Space toggles one category and retains focus with the list closed");
    }
    await devTools.evaluate(`document.querySelector('.checkpoint-categories button[value=updates]').focus()`);
    for (const type of ["keyDown", "keyUp"]) {
        await devTools.call("Input.dispatchKeyEvent", {type, key: " ", code: "Space", windowsVirtualKeyCode: 32});
    }
    assert.equal(await devTools.evaluate(`document.activeElement?.value === 'updates'
        && document.querySelector('.turn-outline > button').textContent==='Codex updates'`), true);
    await devTools.evaluate(`document.querySelector('.turn-outline > button').click()`);
    await waitUntil(devTools, `document.activeElement?.matches('.checkpoint-entry[aria-current=true]')`, "selected update receives focus");
    await devTools.evaluate(`document.querySelector('.turn-outline .menu-popover').hidePopover();
        document.querySelector('.checkpoint-categories button[value=updates]').click()`);
}

const {server, url} = await staticServer();
const profile = await mkdtemp(join(tmpdir(), "codexui-browser-qualification."));
let chrome;
let chromeErrors = "";
let devTools;

try {
    const port = await availableLoopbackPort();
    const constrainedRunnerArguments = process.env.CI
        ? ["--no-sandbox", "--disable-dev-shm-usage"]
        : [];
    chrome = spawn(executable, ["--headless=new", "--disable-gpu", "--no-first-run",
        ...constrainedRunnerArguments,
        "--no-default-browser-check", "--remote-debugging-address=127.0.0.1",
        `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`,
        "--window-size=760,900", "--noerrdialogs", url], {stdio: ["ignore", "ignore", "pipe"]});
    chrome.stderr.on("data", chunk => { chromeErrors = `${chromeErrors}${chunk}`.slice(-8000); });
    devTools = await DevTools.connect(await pageTarget(port));
    const browserVersion = await devTools.call("Browser.getVersion");
    await devTools.call("Runtime.enable");
    await waitUntil(devTools, `document.querySelector(".top-actions")`, "CodexUI application shell");
    if (process.env.CODEXUI_BROWSER_ASYNC_QUESTIONS_ONLY) {
        await setWidth(devTools, 1280);
        await devTools.evaluate(applicationProfileSetup);
        console.log(JSON.stringify({asyncQuestions: await qualifyAsyncQuestions(devTools), browser: browserVersion.product}));
        if (process.env.CODEXUI_TEST_EVIDENCE_DIR) {
            await mkdir(process.env.CODEXUI_TEST_EVIDENCE_DIR, {recursive: true});
            for (const width of [1280, 380]) {
                await setWidth(devTools, width);
                const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
                await writeFile(join(process.env.CODEXUI_TEST_EVIDENCE_DIR, `browser-answer-${width}.png`), Buffer.from(screenshot.data, "base64"));
            }
        }
    } else if (process.env.CODEXUI_BROWSER_SUBMIT_SCROLL_ONLY) {
        await setWidth(devTools, 1280);
        await devTools.evaluate(applicationProfileSetup);
        console.log(JSON.stringify({submissionScroll: await qualifySubmitScroll(devTools), browser: browserVersion.product}));
    } else if (process.env.CODEXUI_BROWSER_INSPECTION_ONLY) {
        await setWidth(devTools, 1280);
        await devTools.evaluate(applicationProfileSetup);
        console.log(JSON.stringify({inspection: await qualifyInspection(devTools), browser: browserVersion.product}));
    } else if (process.env.CODEXUI_BROWSER_CHECKPOINTS_ONLY) {
        await setWidth(devTools, 1280);
        await devTools.evaluate(applicationProfileSetup);
        const checkpoints = await devTools.evaluate(checkpointCheck);
        console.log(JSON.stringify({checkpoints}));
        await checkCategoryKeyboard(devTools);
        await devTools.evaluate(`globalThis.codexuiApplicationProfile.socket.send=globalThis.codexuiCheckpointFixtureSend;
            [...document.querySelectorAll('.thread-row')].find(row=>row.textContent.includes('Checkpoint fixture')).click()`);
        await waitUntil(devTools, `document.querySelectorAll('.turn-section').length===${checkpointContract.turns.length}`, "checkpoint screenshot fixture");
        await devTools.evaluate(`document.querySelector('.turn-outline > button').click()`);
        await waitUntil(devTools, `document.querySelectorAll('.turn-outline .checkpoint-entry').length===${checkpointContract.expected.all.length + 1}`, "checkpoint columns");
        if (process.env.CODEXUI_TEST_EVIDENCE_DIR) {
            await mkdir(process.env.CODEXUI_TEST_EVIDENCE_DIR, {recursive:true});
            const screenshot = await devTools.call("Page.captureScreenshot", {format:"png"});
            await writeFile(join(process.env.CODEXUI_TEST_EVIDENCE_DIR, "browser-checkpoint-columns.png"), Buffer.from(screenshot.data,"base64"));
        }
        console.log(JSON.stringify({checkpoints, browser:browserVersion.product}));
        for (const [name, value] of Object.entries(checkpoints)) {
            assert.equal(value, true, `Checkpoint navigation: ${name}`);
        }

        await devTools.evaluate(`document.querySelector('.turn-outline .menu-popover').hidePopover()`);
        await checkHistoryNavigation(devTools);
        const header = await checkNavigationHeader(devTools);
        console.log(JSON.stringify({headerChecks: header.navigationGeometry.length, touch: header.touchNavigation}));
    } else if (process.env.CODEXUI_BROWSER_MCP_APPROVALS_ONLY) {
        await setWidth(devTools, 1280);
        await devTools.evaluate(applicationProfileSetup);
        const contract = JSON.parse(await readFile(resolve(toolDirectory, "../../tests/fixtures/frontend-presentation.json"), "utf8"));
        for (const fixture of contract.pendingRequestCases.filter(entry => entry.id === "mcp-browser-upload-extension-metadata"
            || entry.id.startsWith("mcp-required-"))) {
            console.log(JSON.stringify({fixture: fixture.id, mcpApprovals: await qualifyMcpApprovals(devTools, fixture), browser: browserVersion.product}));
        }
    } else if (process.env.CODEXUI_BROWSER_CONTEXT_MENUS_ONLY || process.env.CODEXUI_BROWSER_UI_INVENTORY_ONLY || process.env.CODEXUI_BROWSER_LARGE_LISTS_ONLY) {
        await setWidth(devTools, 1280);
        await devTools.evaluate(applicationProfileSetup);
        console.log(JSON.stringify({contextMenus: await qualifyContextMenus(devTools), browser: browserVersion.product}));
        if (process.env.CODEXUI_BROWSER_LARGE_LISTS_ONLY) { console.log(JSON.stringify({listWindowing: await qualifyListWindowing(devTools)})); }
        if (process.env.CODEXUI_BROWSER_UI_INVENTORY_ONLY) { console.log(JSON.stringify({uiInventory: await qualifyUiInventory(devTools)})); }
        if (process.env.CODEXUI_BROWSER_SCREENSHOTS) {
            await mkdir(process.env.CODEXUI_BROWSER_SCREENSHOTS, {recursive: true});
            const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
            await writeFile(join(process.env.CODEXUI_BROWSER_SCREENSHOTS, "context-menus.png"), Buffer.from(screenshot.data, "base64"));
            if (process.env.CODEXUI_BROWSER_CONTEXT_MENUS_ONLY) {
                for (const width of [380, 1280]) {
                    for (const deviceScaleFactor of [1, 1.25, 1.5, 2]) {
                        await devTools.call("Emulation.setDeviceMetricsOverride", {width, height: 900, deviceScaleFactor, mobile: false});
                        await devTools.evaluate(`document.querySelector('[aria-labelledby="thread-options-title"] textarea:not(:disabled)').focus()`);
                        await devTools.call("Input.dispatchKeyEvent", {type: "keyDown", key: "Tab", code: "Tab", windowsVirtualKeyCode: 9});
                        await devTools.call("Input.dispatchKeyEvent", {type: "keyUp", key: "Tab", code: "Tab", windowsVirtualKeyCode: 9});
                        assert.equal(await devTools.evaluate(`(() => {
                            const dialog = document.querySelector('[aria-labelledby="thread-options-title"]');
                            const box = dialog.getBoundingClientRect();
                            return document.activeElement.textContent === "Cancel" && box.left >= 0 && box.right <= innerWidth + 1
                                && box.top >= 0 && box.bottom <= innerHeight + 1;
                        })()`), true, `Resume dialog keyboard access and bounds at ${width}px DPR ${deviceScaleFactor}`);
                        const image = await devTools.call("Page.captureScreenshot", {format: "png"});
                        await writeFile(join(process.env.CODEXUI_BROWSER_SCREENSHOTS, `resume-${width}-${deviceScaleFactor}.png`), Buffer.from(image.data, "base64"));
                    }
                }
            }
        }
    } else {
    await setWidth(devTools, 760);
    await waitUntil(devTools, `document.querySelectorAll(".responsive-pane-button").length===2`, "760px drawer controls");
    assertTopBar(await devTools.evaluate(fullTopBarMeasurement), 760);
    const focus = await devTools.evaluate(`(()=>{const input=document.querySelector(".connection-control input");document.querySelector(".connection-menu > button").click();input.focus();
        const style=getComputedStyle(input);return [style.outlineStyle,style.outlineWidth,style.outlineColor]})()`);
    assert.deepEqual(focus, ["solid", "2px", "rgb(84, 113, 166)"]);

    const opened = await devTools.evaluate(`(async()=>{[...document.querySelectorAll(".responsive-pane-button")]
        .find(button=>button.textContent.includes("Inspector")).click();await new Promise(done=>setTimeout(done,30));
        const drawer=document.querySelector("#inspector-pane");return {focus:document.activeElement?.getAttribute("aria-label"),
        inert:[...document.querySelectorAll("[data-modal-background]")].every(element=>element.hasAttribute("inert")&&element.getAttribute("aria-hidden")==="true"),
        role:drawer?.getAttribute("role"),modal:drawer?.getAttribute("aria-modal")}})()`);
    assert.deepEqual(opened, {focus: "Close Inspector drawer", inert: true, role: "dialog", modal: "true"});
    const trapped = await devTools.evaluate(`(()=>{document.dispatchEvent(new KeyboardEvent("keydown",{key:"Tab",shiftKey:true,bubbles:true,cancelable:true}));
        const backward=document.activeElement?.textContent?.trim();document.dispatchEvent(new KeyboardEvent("keydown",{key:"Tab",bubbles:true,cancelable:true}));
        return {backward,forward:document.activeElement?.getAttribute("aria-label")}})()`);
    assert.deepEqual(trapped, {backward: "Info", forward: "Close Inspector drawer"});
    const closed = await devTools.evaluate(`(async()=>{document.dispatchEvent(new KeyboardEvent("keydown",{key:"Escape",bubbles:true,cancelable:true}));
        await new Promise(done=>setTimeout(done,30));return {drawer:Boolean(document.querySelector("#inspector-pane")),
        focus:document.activeElement?.getAttribute("aria-controls"),inert:[...document.querySelectorAll("[data-modal-background]")].some(element=>element.hasAttribute("inert"))}})()`);
    assert.deepEqual(closed, {drawer: false, focus: "inspector-pane", inert: false});

    await devTools.evaluate(`[...document.querySelectorAll(".responsive-pane-button")].find(button=>button.textContent.includes("Threads")).click()`);
    await wait(30);
    await setWidth(devTools, 900);
    await waitUntil(devTools, `!document.querySelector("#thread-pane")&&!([...document.querySelectorAll(".responsive-pane-button")]
        .some(button=>button.textContent.includes("Threads")))`, "tablet drawer fallback");
    const fallback = await devTools.evaluate(`({drawer:Boolean(document.querySelector("#thread-pane")),
        focusTag:document.activeElement?.tagName,focusClass:document.activeElement?.className,
        threadTrigger:[...document.querySelectorAll(".responsive-pane-button")].some(button=>button.textContent.includes("Threads")),
        overflow:document.documentElement.scrollWidth-document.documentElement.clientWidth,
        width:innerWidth,mobile:matchMedia("(max-width: 760px)").matches})`);
    assert.deepEqual(fallback, {drawer: false, focusTag: "MAIN", focusClass: "conversation-pane", threadTrigger: false,
        overflow: 0, width: 900, mobile: false});

    for (const width of [521, 360]) {
        await setWidth(devTools, width);
        await waitUntil(devTools, `document.querySelectorAll(".responsive-pane-button").length===2`, `${width}px drawer controls`);
        const measurement = await devTools.evaluate(fullTopBarMeasurement);
        assertTopBar(measurement, width);
        assert.deepEqual(measurement.drawers, ["☰ Threads", "ⓘ Inspector"]);
    }
    await devTools.evaluate(`document.querySelector(".qualification-control")?.remove()`);
    await devTools.call("Emulation.setTouchEmulationEnabled", {enabled: true, maxTouchPoints: 1});
    await waitUntil(devTools, `matchMedia("(pointer: coarse)").matches`, "coarse-pointer media query");
    const touch = await devTools.evaluate(`({coarse:matchMedia("(pointer: coarse)").matches,
        paneHeight:document.querySelector(".responsive-pane-button").getBoundingClientRect().height,
        viewHeight:document.querySelector(".conversation-view-controls button").getBoundingClientRect().height})`);
    assert.equal(touch.coarse, true);
    assert(touch.paneHeight >= 44 && touch.viewHeight >= 44);

    await devTools.call("Emulation.setTouchEmulationEnabled", {enabled: false});
    await setWidth(devTools, 1280);
    await waitUntil(devTools, `document.querySelector(".thread-list")&&document.querySelector(".inspector-pane")`,
        "desktop application profile layout");
    await devTools.call("Performance.enable");
    const setup = await devTools.evaluate(applicationProfileSetup);
    assert.equal(setup.resumeRequests, 1, "the application profile starts with one metadata-only resume");
    assert.deepEqual(setup.resumeParams, {threadId: "profile", excludeTurns: true});
    assert.equal(setup.catalogUpdated, true,
        "an unchanged settings draft reprojects refreshed model and permission catalogs");
    const exactInteraction = await devTools.evaluate(exactInteractionLifetimeCheck);
    assert.deepEqual(exactInteraction, {
        composerImmediate: "retain authored text", composerSettled: "retain authored text",
        turnStartsBefore: 0, turnStartsAfter: 0, rowRetained: true, focusRetained: true,
        levelBefore: "2", levelAfter: "1", menuFocused: true, menuClosed: true, focusReturned: true,
    });

    if (process.env.CODEXUI_BROWSER_CPU_PROFILE) {
        await devTools.call("Profiler.enable");
        await devTools.call("Profiler.setSamplingInterval", {interval: 100});
        await devTools.call("Profiler.start");
    }
    const beforeHydrate = await performanceSnapshot(devTools);
    const hydrateResult = await devTools.evaluate(applicationProfileHydrate);
    const afterHydrate = await performanceSnapshot(devTools);
    if (process.env.CODEXUI_BROWSER_CPU_PROFILE) {
        const {profile} = await devTools.call("Profiler.stop");
        await writeFile(`${process.env.CODEXUI_BROWSER_CPU_PROFILE}.hydrate`, JSON.stringify(profile));
    }
    const hydratePerformance = performanceDelta(beforeHydrate, afterHydrate);
    assert.deepEqual({items: hydrateResult.authoritativeItems, cards: hydrateResult.visibleCards,
        history: hydrateResult.hasHistoryBoundary}, {items: 10_000, cards: 80, history: true});
    assert.deepEqual({turns: hydrateResult.turnPages, items: hydrateResult.itemPages}, {turns: 1, items: 160});
    checkTiming(hydrateResult.wallMilliseconds <= applicationPerformanceLimits.hydrateWallMilliseconds
        && hydratePerformance.taskMilliseconds <= applicationPerformanceLimits.hydrateTaskMilliseconds,
        `10k App hydration exceeded its gate: ${hydrateResult.wallMilliseconds}/${hydratePerformance.taskMilliseconds} ms`);
    checkPerformance(hydratePerformance.layouts <= 2 && hydratePerformance.styleRecalculations <= 2,
        `10k App hydration caused ${hydratePerformance.layouts} layouts and ${hydratePerformance.styleRecalculations} style passes`);

    const prepareResult = await devTools.evaluate(applicationProfilePrepare);
    assert.equal(prepareResult.settingsControls, 11);
    const beforeIdle = await performanceSnapshot(devTools);
    // This is the measured idle interval, not a warm-up: do not drive browser work to observe inactivity.
    await wait(1000 / 30);
    const idlePerformance = performanceDelta(beforeIdle, await performanceSnapshot(devTools));
    checkTiming(idlePerformance.taskMilliseconds <= applicationPerformanceLimits.idleTaskMilliseconds,
        `idle App exceeded its task gate: ${idlePerformance.taskMilliseconds} ms`);
    checkPerformance(idlePerformance.layouts === 0 && idlePerformance.styleRecalculations === 0,
        `idle App exceeded its zero-work gate: ${idlePerformance.layouts}/${idlePerformance.styleRecalculations} passes`);
    const beforeNoOp = await performanceSnapshot(devTools);
    const noOpResult = await devTools.evaluate(applicationProfileNoOp);
    const afterNoOp = await performanceSnapshot(devTools);
    const noOpPerformance = performanceDelta(beforeNoOp, afterNoOp);
    assert(noOpResult.gridStable && noOpResult.controlsStable && noOpResult.optionsStable,
        "a semantic settings no-op replaced its visual objects");
    assert(noOpResult.focusStable && noOpResult.scrollStable
        && noOpResult.activityBefore === noOpResult.activityAfter,
    "a semantic settings no-op changed focus, scroll, or displayed activity");
    assert.equal(noOpResult.settingsStructuralMutations, 0);
    assert.equal(noOpResult.conversationStructuralMutations, 0);
    checkPerformance(noOpResult.headerMutations.length === 0, "a semantic settings no-op changed navigation header attributes");
    checkPerformance(noOpPerformance.layouts === 0, "a semantic settings no-op caused layout");
    checkPerformance(noOpPerformance.styleRecalculations === 0, "a semantic settings no-op caused style recalculation");
    checkTiming(noOpPerformance.taskMilliseconds <= applicationPerformanceLimits.semanticNoOpTaskMilliseconds,
        `semantic settings no-op exceeded its task gate: ${noOpPerformance.taskMilliseconds} ms`);

    if (process.env.CODEXUI_BROWSER_CPU_PROFILE) {
        await devTools.call("Profiler.enable");
        await devTools.call("Profiler.setSamplingInterval", {interval: 100});
        await devTools.call("Profiler.start");
    }
    const beforeStream = await performanceSnapshot(devTools);
    const streamResult = await devTools.evaluate(applicationProfileStream);
    const afterStream = await performanceSnapshot(devTools);
    if (process.env.CODEXUI_BROWSER_CPU_PROFILE) {
        const {profile} = await devTools.call("Profiler.stop");
        await writeFile(process.env.CODEXUI_BROWSER_CPU_PROFILE, JSON.stringify(profile));
    }
    const streamPerformance = performanceDelta(beforeStream, afterStream);
    assert.equal(streamResult.streamedDeltas, 2_000);
    assert.equal(streamResult.textGrowth, 2_000);
    assert(streamResult.targetCardStable && streamResult.targetTextStable && streamResult.cardsStable,
        "streaming replaced the visible card or Markdown text object");
    assert(streamResult.controlsStable && streamResult.optionsStable && streamResult.focusStable,
        "conversation streaming replaced unchanged settings controls");
    assert(streamResult.followingGapBefore <= 1 && streamResult.followingGapAfter <= 1,
        `following-tail drifted from ${streamResult.followingGapBefore} to ${streamResult.followingGapAfter}px`);
    assert.equal(streamResult.settingsStructuralMutations, 0);
    assert.equal(streamResult.conversationStructuralMutations, 0);
    assert(streamResult.targetTextMutations <= 1,
        `2,000 coalesced deltas caused ${streamResult.targetTextMutations} text mutations`);
    checkTiming(streamResult.ingestMilliseconds <= applicationPerformanceLimits.streamIngestMilliseconds
        && streamResult.settledMilliseconds <= applicationPerformanceLimits.streamSettledMilliseconds
        && streamPerformance.taskMilliseconds <= applicationPerformanceLimits.streamTaskMilliseconds,
    `2k App stream exceeded its gate: ${streamResult.ingestMilliseconds}/${streamResult.settledMilliseconds}/${streamPerformance.taskMilliseconds} ms`);
    checkPerformance(streamPerformance.layouts <= 2 && streamPerformance.styleRecalculations <= 2,
        `2k App stream caused ${streamPerformance.layouts} layouts and ${streamPerformance.styleRecalculations} style passes`);

    const detachedResult = await devTools.evaluate(applicationProfileDetachedStream);
    assert(detachedResult.detachedBefore > 24 && detachedResult.detachedAfter > 24,
        "a manually detached viewport resumed following-tail");
    assert(detachedResult.anchorStable && detachedResult.anchorTopDelta <= 1 && detachedResult.sourceGrowth === 2_700,
        `paused anchor moved ${detachedResult.anchorTopDelta}px across an above-anchor stream update`);

    const workspaceDom = await devTools.evaluate(workspaceDomContract);
    assert.deepEqual(workspaceDom, {activeDisabled: true, singleWorkspaceField: true, cancelled: true,
        pending: true, confirmed: true, exactTarget: true, failure: true, ownership: true, moved: true, workspaceRoots: true, selectedRoot: true, forkRoots: true, forkManual: true, pickerSource: true, pickerFolders: true, selectedFolder: true, manualPending: true, browsedOnly: true, pickerCancelled: true});
    const workspaceGeometry = [];
    if (process.env.CODEXUI_BROWSER_SCREENSHOTS) {
        await mkdir(process.env.CODEXUI_BROWSER_SCREENSHOTS, {recursive: true});
    }
    for (const dpr of [1, 1.25, 1.5, 2]) {
        for (const width of [360, 760, 1280]) {
            await devTools.call("Emulation.setDeviceMetricsOverride", {width, height: 900, deviceScaleFactor: dpr, mobile: false});
            await waitUntil(devTools, `innerWidth===${width}`, "workspace viewport");
            for (const font of ["", "20px"]) {
                await devTools.evaluate(`(async()=>{document.querySelector(".thread-heading-context").style.fontSize=${JSON.stringify(font)};await new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));})()`);
                const geometry = await devTools.evaluate(`(()=>{const path=document.querySelector(".thread-workspace"),r=path.getBoundingClientRect();return {overflow:document.documentElement.scrollWidth-innerWidth,left:r.left,right:r.right,width:r.width,fullPath:path.title.startsWith("/remote/")};})()`);
                assert.equal(geometry.overflow, 0, `long workspace overflow at DPR ${dpr}, ${width}px, font ${font}`);
                assert(geometry.fullPath && geometry.left >= 0 && geometry.right <= width && geometry.width <= 300,
                    "workspace preserves full accessible path within bounded visible geometry");
                workspaceGeometry.push({dpr, width, font: font || "normal", ...geometry});
                if (process.env.CODEXUI_BROWSER_SCREENSHOTS) {
                    const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
                    await writeFile(join(process.env.CODEXUI_BROWSER_SCREENSHOTS, `workspace-${dpr}-${width}-${font || "normal"}.png`), Buffer.from(screenshot.data, "base64"));
                }
            }
        }
    }
    await devTools.evaluate(`document.querySelector(".thread-heading-context").style.fontSize=""`);
    await setWidth(devTools, 1280);
    const settingsDom = await devTools.evaluate(applicationSettingsDomContract);
    assert.equal(settingsDom.labelsAssociated, true, "every settings control has one visible label association");
    assert.deepEqual({model: settingsDom.modelDescription, profile: settingsDom.profileDescription},
        {model: "Primary model", profile: "Workspace access"});
    assert.deepEqual(settingsDom.unknownApproval, {value: "future-policy", label: "Future policy"});
    assert.deepEqual(settingsDom.unsupportedStyle,
        {disabled: true, title: "The selected model does not support style choices"});
    assert.deepEqual(settingsDom.fullAccessNetwork,
        {value: "enabled", disabled: true, title: "Full access already includes network access", color: "rgb(152, 162, 179)", background: "rgb(246, 248, 251)"});
    assert.deepEqual(settingsDom.profileSelected,
        {value: ":workspace", access: "default", network: "default"});
    assert.match(settingsDom.changedText, /11 changed/u);
    const {threadId, clientUserMessageId, input, ...settingsParams} = settingsDom.params;
    assert.equal(threadId, "profile");
    assert.equal(typeof clientUserMessageId, "string");
    assert.deepEqual(input, [{type: "text", text: "settings DOM contract", text_elements: []}]);
    assert.deepEqual(settingsParams, {
        model: "gpt-a", effort: "low", personality: "friendly", approvalPolicy: "never",
        approvalsReviewer: "auto_review", serviceTier: "fast", summary: "concise",
        permissions: null,
        sandboxPolicy: {type: "workspaceWrite", writableRoots: [], networkAccess: true,
            excludeTmpdirEnvVar: false, excludeSlashTmp: false},
        collaborationMode: {mode: "plan", settings: {model: "gpt-a", developer_instructions: null,
            reasoning_effort: "low"}},
    });

    await devTools.call("Emulation.setDeviceMetricsOverride", {width: 1280, height: 1400, deviceScaleFactor: 1, mobile: false});
    const checkpoints = await devTools.evaluate(checkpointCheck);
    for (const [name, value] of Object.entries(checkpoints)) {
        assert.equal(value, true, `Checkpoint navigation: ${name}`);
    }
    console.log(JSON.stringify({checkpoints}));
    await checkCategoryKeyboard(devTools);

    const navigation = await checkHistoryNavigation(devTools);
    if (process.env.CODEXUI_TEST_EVIDENCE_DIR) {
        await mkdir(process.env.CODEXUI_TEST_EVIDENCE_DIR, {recursive: true});
        await devTools.call("Emulation.setDeviceMetricsOverride", {width: 1600, height: 1000, deviceScaleFactor: 1, mobile: false});
        await devTools.evaluate(`new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)))`);
        const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
        await writeFile(join(process.env.CODEXUI_TEST_EVIDENCE_DIR, "browser-thread-navigation.png"), Buffer.from(screenshot.data, "base64"));
    }
    const {headerKeyboardOrder, navigationGeometry, touchNavigation} = await checkNavigationHeader(devTools);
    const catchup = await qualifyCatchup(devTools);
    const turnRemoval = await devTools.evaluate(turnRemovalCheck);
    assert.deepEqual(turnRemoval, {headerLayout: {aligned: true, startsOnly: true, leftGroup: true, singleRow: true, buttons: true}, geometryStable: true, cancelDefault: true, cancelledRequests: 0,
        lostAuthorityDisabled: true, requests: 1, parameters: {threadId: "removal-ui", beforeTurnId: "removal-3"},
        retainedTurns: 2, anchorOffsetDelta: 0, confirmationScope: true});
    if (process.env.CODEXUI_TEST_EVIDENCE_DIR) {
        await mkdir(process.env.CODEXUI_TEST_EVIDENCE_DIR, {recursive: true});
        const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
        await writeFile(join(process.env.CODEXUI_TEST_EVIDENCE_DIR, "browser-turn-removal.png"), Buffer.from(screenshot.data, "base64"));
    }
    await devTools.call("Emulation.setTouchEmulationEnabled", {enabled: false});
    await setWidth(devTools, 1280);
    const attachments = await devTools.evaluate(attachmentDomContract);
    console.log(JSON.stringify({attachmentChecks: attachments}));
    for (const [name, passed] of Object.entries(attachments)) { assert.equal(passed, true, `Attachment picker: ${name}`); }
    const desktopBrowser = await devTools.evaluate(desktopBrowserContract);
    console.log(JSON.stringify({desktopBrowser}));
    for (const [name, passed] of Object.entries(desktopBrowser)) { assert.equal(passed, true, `Desktop file browser: ${name}`); }
    await devTools.call("Input.dispatchKeyEvent", {type: "keyDown", key: "Escape", code: "Escape", windowsVirtualKeyCode: 27});
    await devTools.call("Input.dispatchKeyEvent", {type: "keyUp", key: "Escape", code: "Escape", windowsVirtualKeyCode: 27});
    await waitUntil(devTools, `!document.querySelector('.file-selection-menu .menu-popover')?.matches(':popover-open')`, "file context menu dismissed");
    assert(await devTools.evaluate(`!!document.querySelector('dialog[aria-label="Attach files"]')`), "Escape dismisses the menu before the selection dialog");
    await devTools.evaluate(`[...document.querySelector('dialog[aria-label="Attach files"]').querySelectorAll('button')].find(button=>button.textContent==="Cancel").click()`);
    const attachmentGeometry = [];
    for (const dpr of [1, 1.25, 1.5, 2]) {
        for (const width of [360, 680]) {
            await devTools.call("Emulation.setDeviceMetricsOverride", {width, height: 900, deviceScaleFactor: dpr, mobile: false});
            for (const source of ["server", "local"]) {
                const geometry = await devTools.evaluate(`(async()=>{
                    const frame=()=>new Promise(done=>requestAnimationFrame(()=>requestAnimationFrame(done)));
                    [...document.querySelectorAll('.composer button')].find(button=>button.textContent==="Attach files").click();await frame();
                    const dialog=document.querySelector('dialog[aria-label="Attach files"]');
                    const input=dialog.querySelector('input');Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,"value").set.call(input,"/server/"+"long-directory-".repeat(40));input.dispatchEvent(new Event("input",{bubbles:true}));await frame();
                    [...dialog.querySelectorAll('button')].find(button=>button.textContent==="Open directory").click();await frame();
                    const original=window.showDirectoryPicker;
                    if(${JSON.stringify(source)}==="local"){
                        window.showDirectoryPicker=async()=>({name:"local-"+"long-directory-".repeat(40),kind:"directory",async *values(){yield {name:"long-file-".repeat(40)+".png",kind:"file"};}});
                        const choice=dialog.querySelector('header select');choice.value="local";choice.dispatchEvent(new Event("change",{bubbles:true}));await frame();
                    }
                    const rect=dialog.getBoundingClientRect(),list=dialog.querySelector('[role="listbox"][aria-label="Files and directories"]').getBoundingClientRect();
                    const controls=[...dialog.querySelectorAll('button,input,select')].map(element=>element.getBoundingClientRect());
                    const result={overflow:document.documentElement.scrollWidth-innerWidth,dialogOverflow:dialog.scrollWidth-dialog.clientWidth,
                        contained:rect.left>=0&&rect.right<=innerWidth&&list.left>=rect.left&&list.right<=rect.right,
                        usable:controls.every(control=>control.width>=24&&control.height>=24&&control.left>=rect.left&&control.right<=rect.right),
                        source:dialog.querySelector('header select').value};
                    window.showDirectoryPicker=original;return result;
                })()`);
                assert.deepEqual(geometry, {overflow: 0, dialogOverflow: 0, contained: true, usable: true, source}, `Attachment layout DPR ${dpr}, ${width}px, ${source}`);
                attachmentGeometry.push({dpr, width, ...geometry});
                if (process.env.CODEXUI_BROWSER_SCREENSHOTS) {
                    const screenshot = await devTools.call("Page.captureScreenshot", {format: "png"});
                    await writeFile(join(process.env.CODEXUI_BROWSER_SCREENSHOTS, `picker-${source}-${dpr}-${width}.png`), Buffer.from(screenshot.data, "base64"));
                }
                await devTools.evaluate(`[...document.querySelector('dialog[aria-label="Attach files"]').querySelectorAll('button')].find(button=>button.textContent==="Cancel").click()`);
            }
        }
    }
    console.log(JSON.stringify({desktopBrowser, attachments, attachmentGeometry, navigation, headerKeyboardOrder, navigationGeometry, touchNavigation, turnRemoval, workspaceDom, workspaceGeometry, catchup, browser: browserVersion.product, widths: [760, 521, 360], overflow: 0,
        drawerFocus: "qualified", focusTrap: "qualified", breakpointFallback: "qualified", coarseTargets: "44px",
        appPerformance: {limits: applicationPerformanceLimits, hydrate: {...hydrateResult, ...hydratePerformance},
            idle: idlePerformance, semanticNoOp: {...noOpResult, ...noOpPerformance},
            stream: {...streamResult, ...streamPerformance},
            detachedStream: detachedResult,
            nodes: afterStream.Nodes, jsHeapBytes: afterStream.JSHeapUsedSize}}, null, 2));
    console.log(JSON.stringify({asyncQuestions: await qualifyAsyncQuestions(devTools)}));
    assert.deepEqual(performanceFailures, [], "Browser performance qualification failed");
    }
} catch (error) {
    if (chromeErrors) process.stderr.write(chromeErrors);
    throw error;
} finally {
    devTools?.close();
    chrome?.kill("SIGTERM");
    if (chrome && chrome.exitCode === null)
        await Promise.race([new Promise(complete => chrome.once("exit", complete)), wait(1000)]);
    if (chrome?.exitCode === null) {
        chrome.kill("SIGKILL");
        await Promise.race([new Promise(complete => chrome.once("exit", complete)), wait(1000)]);
    }
    await new Promise(complete => server.close(complete));
    await rm(profile, {recursive: true, force: true, maxRetries: 5, retryDelay: 100});
}
