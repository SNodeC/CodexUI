import assert from "node:assert/strict";
import test from "node:test";
import {readFileSync} from "node:fs";
import {BrowserFrontendSession} from "../dist/app/BrowserFrontendSession.js";
import {FakeSocket, appserver, requests, respond, reject, readyProvider, completeThreadDiscovery, completeControllerHydration} from "./browser-harness.mjs";

const fixture = JSON.parse(readFileSync(new URL("../../tests/fixtures/thread-subscriptions.json", import.meta.url)));
const settle = async () => { for (let pass = 0; pass < 12; ++pass) { await Promise.resolve(); } };
const closeThread = socket => socket.receive(appserver({method: "thread/closed", params: {threadId: "source"}}));

async function setup(materialized = true, holdMetadata = false) {
    const socket = new FakeSocket();
    const send = socket.send.bind(socket);
    socket.send = data => {
        send(data);
        const envelope = JSON.parse(data);
        if (!holdMetadata && envelope.kind === "appserver" && envelope.payload.method === "fs/getMetadata") {
            queueMicrotask(() => respond(socket, envelope, {isFile: materialized}));
        }
    };
    const session = new BrowserFrontendSession("ws://bridge.test/", () => socket);
    session.connect(); socket.open(); await readyProvider(socket, "subscription-test");
    respond(socket, requests(socket, "thread/list").at(-1), {data: [
        {id: "source", cwd: "/tmp", path: "/saved/source", status: {type: "idle"}},
        {id: "other", cwd: "/tmp", path: "/saved/other", status: {type: "notLoaded"}},
    ]});
    await completeThreadDiscovery(socket);
    session.selectThread("source");
    await completeControllerHydration(socket, {id: "source", cwd: "/tmp", path: "/saved/source", status: {type: "idle"},
        turns: [{id: "retained", status: "completed", items: []}]});
    const items = requests(socket, "thread/items/list").at(-1);
    if (items) {
        respond(socket, items, {data: [{id: "message", type: "agentMessage", text: "Retained history"}], nextCursor: null});
    }
    await settle();
    return {session, socket, resumes: requests(socket, "thread/resume").length};
}

for (const scenario of fixture.cases) {
    test(`thread subscriptions: ${scenario.name}`, async () => {
        const {session, socket, resumes} = await setup(scenario.failure !== "persistence");
        const source = session.model.thread("source");
        const turn = source.turns.get("retained");
        try {
            session.unsubscribeThread("source"); await settle();
            const unsubscribe = requests(socket, "thread/unsubscribe").at(-1);
            assert.equal(!!unsubscribe, scenario.failure !== "persistence");
            assert.equal(requests(socket, "thread/resume").length, resumes);
            if (scenario.closeBeforeAck) {
                closeThread(socket);
                assert.equal(requests(socket, "thread/resume").length, resumes, "wait for unsubscribe acknowledgement too");
            }
            if (scenario.duplicateBeforeAck) {
                session.unsubscribeThread("source");
            }
            if (scenario.failure === "persistence") {
                assert.equal(session.threadSubscriptionPhase("source"), "");
            } else if (scenario.failure === "unsubscribe") {
                reject(socket, unsubscribe, "unsubscribe rejected");
            } else {
                respond(socket, unsubscribe, {status: scenario.status});
            }
            await settle();
            if (scenario.duplicateAfterAck) {
                session.unsubscribeThread("source");
            }
            if (!scenario.closeBeforeAck && scenario.status !== "notLoaded" && scenario.failure !== "unsubscribe" && scenario.failure !== "persistence") {
                assert.equal(requests(socket, "thread/resume").length, resumes);
                closeThread(socket);
                await settle();
            }
            const shouldResume = !scenario.duplicateBeforeAck && !scenario.duplicateAfterAck && scenario.failure !== "unsubscribe" && scenario.failure !== "persistence";
            assert.equal(requests(socket, "thread/resume").length, resumes, "unsubscribe never initiates a resume");
            if (shouldResume) {
                session.resumeThread("source", scenario.options);
            }
            assert.equal(requests(socket, "thread/resume").length, resumes + Number(shouldResume));
            if (shouldResume) {
                const resume = requests(socket, "thread/resume").at(-1);
                assert.deepEqual(resume.payload.params, {...scenario.options, threadId: "source", excludeTurns: true});
                if (scenario.failure === "resume") {
                    reject(socket, resume, "resume rejected");
                } else {
                    respond(socket, resume, {thread: {id: "source", status: {type: "idle"}}});
                }
                await settle();
                assert.equal(session.threadSubscriptionPhase("source"), scenario.failure ? "paused" : "");
            }
            assert.equal(session.model.thread("source"), source);
            assert.equal(source.turns.get("retained"), turn);
            assert.equal(session.getSnapshot().selectedThreadId, "source");
            assert.equal(requests(socket, "thread/unsubscribe").length, scenario.failure === "persistence" ? 0 : 1, "unsubscribe is never repeated");
            if (scenario.failure) {
                assert.match(session.getSnapshot().notice, /rejected|not materialized/u);
                assert.deepEqual(session.resumeOptions("source"), scenario.options, "failed replacement text remains available for retry");
            }
        } finally { session.dispose(); }
    });
}

for (const retirement of ["control", "deleted", "disconnect"]) {
    test(`persistence check cannot unsubscribe after ${retirement}`, async () => {
        const {session, socket} = await setup(true, true);
        try {
            session.unsubscribeThread("source");
            const metadata = requests(socket, "fs/getMetadata").at(-1);
            assert.equal(metadata.payload.params.path, "/saved/source");
            if (retirement === "control") {
                socket.receive({kind: "bridge.controller", connectionId: "another-client", role: "observer"});
                socket.receive({kind: "bridge.controller", connectionId: "subscription-test", role: "controller"});
                session.unsubscribeThread("source");
                assert.equal(requests(socket, "fs/getMetadata").length, 1, "the existing operation owns its request until retirement");
            } else if (retirement === "deleted") {
                socket.receive(appserver({method: "thread/deleted", params: {threadId: "source"}}));
            } else {
                session.disconnect();
            }
            respond(socket, metadata, {isFile: true}); await settle();
            assert.equal(requests(socket, "thread/unsubscribe").length, 0);
        } finally { session.dispose(); }
    });
}

test("plain unsubscribe retains history and explicit resume restores subscription", async () => {
    const {session, socket, resumes} = await setup();
    try {
        const source = session.model.thread("source");
        session.unsubscribeThread("source"); await settle();
        respond(socket, requests(socket, "thread/unsubscribe").at(-1), {status: "unsubscribed"});
        await settle();
        assert.notEqual(source.status.semantic, "notLoaded", "unsubscribe acknowledgement does not invent unloaded status");
        session.selectThread("source"); await settle();
        assert.equal(requests(socket, "thread/resume").length, resumes, "selection does not undo unsubscribe");
        closeThread(socket); await settle();
        assert.equal(source.status.semantic, "notLoaded");
        assert.ok(source.turns.get("retained"));
        session.resumeThread("source");
        const resume = requests(socket, "thread/resume").at(-1);
        assert.deepEqual(resume.payload.params, {threadId: "source", excludeTurns: true});
        respond(socket, resume, {thread: {id: "source", status: {type: "idle"}}}); await settle();
        assert.equal(session.threadSubscriptionPhase("source"), "");
    } finally { session.dispose(); }
});

for (const retirement of ["control", "deleted", "disconnect"]) {
    test(`pending edit is retired on ${retirement}`, async () => {
        const {session, socket, resumes} = await setup();
        try {
            session.resumeThread("source", {developerInstructions: "Never send after retirement"}, undefined, true); await settle();
            const pending = requests(socket, "thread/attachment/list").at(-1);
            session.resumeThread("other");
            const other = requests(socket, "thread/resume").at(-1);
            assert.equal(other.payload.params.threadId, "other", "independent threads remain usable while waiting");
            respond(socket, other, {thread: {id: "other", status: {type: "idle"}}}); await settle();
            if (retirement === "control") {
                socket.receive({kind: "bridge.controller", connectionId: "another-client", role: "observer"});
            } else if (retirement === "deleted") {
                socket.receive(appserver({method: "thread/deleted", params: {threadId: "source"}}));
            } else {
                session.disconnect();
            }
            respond(socket, pending, {data: [], nextCursor: null});
            await settle();
            assert.equal(requests(socket, "thread/inject_items").length, 0);
            assert.equal(requests(socket, "thread/resume").length, resumes + 1);
        } finally { session.dispose(); }
    });
}

test("resume options are rejected for a loaded, active, temporary, unpersisted, or stale target", async () => {
    const {session, socket, resumes} = await setup();
    try {
        const source = session.model.thread("source");
        session.resumeThread("source", {developerInstructions: "Loaded override"});
        assert.equal(requests(socket, "thread/resume").length, resumes);
        const saved = {...source.raw};
        for (const fields of [{ephemeral: true}, {path: null}, {status: {type: "active"}}]) {
            source.raw = {...saved, ...fields};
            if (fields.status) {
                socket.receive(appserver({method: "thread/status/changed", params: {threadId: "source", status: fields.status}}));
            }
            session.resumeThread("source", {developerInstructions: "Rejected"}, undefined, true);
            assert.equal(requests(socket, "thread/unsubscribe").length, 0);
        }
        source.raw = saved;
        session.resumeThread("source", {developerInstructions: "Rejected"}, "obsolete-presentation", true);
        assert.equal(requests(socket, "thread/attachment/list").length, 0);
        assert.equal(requests(socket, "thread/unsubscribe").length, 0);
    } finally { session.dispose(); }
});

for (const unloaded of [false, true]) {
    test(`sending explicitly resumes an unsubscribed thread, unloaded=${unloaded}`, async () => {
        const {session, socket, resumes} = await setup();
        try {
            session.unsubscribeThread("source"); await settle();
            respond(socket, requests(socket, "thread/unsubscribe").at(-1), {status: "unsubscribed"}); await settle();
            if (unloaded) { closeThread(socket); }
            await session.submitPrompt("Explicit new work"); await settle();
            const resume = requests(socket, "thread/resume").at(-1);
            assert.equal(requests(socket, "thread/resume").length, resumes + 1);
            assert.equal(requests(socket, "turn/start").length, 0, "sending first restores the event subscription");
            respond(socket, resume, {thread: {id: "source", status: {type: "idle"}}}); await settle();
            assert.equal(requests(socket, "turn/start").at(-1).payload.params.input[0].text, "Explicit new work");
            assert.equal(session.threadSubscriptionPhase("source"), "");
        } finally { session.dispose(); }
    });
}

test("an unloaded persisted thread can resume by ID without a rollout path", async () => {
    const {session, socket} = await setup();
    try {
        session.model.thread("other").raw.path = null;
        session.resumeThread("other");
        const request = requests(socket, "thread/resume").at(-1);
        assert.equal(request.payload.params.threadId, "other");
        assert.deepEqual(request.payload.params, {threadId: "other", excludeTurns: true});
    } finally { session.dispose(); }
});

const attachmentType = "codexui.developerInstructions";
for (const {edit, resume, failure} of fixture.edits) {
    test("complete instruction change " + JSON.stringify({edit, resume, failure}), async () => {
        const {session, socket, resumes} = await setup();
        const threadId = resume ? "other" : "source";
        const data = [
            {id: "current", attachmentType, identityKey: "10", payload: "old"},
            {id: "ignored", attachmentType: "other", identityKey: "22", payload: "not instructions"},
            {id: "older", attachmentType, identityKey: "9", payload: "earlier"},
        ];
        const list = async (nextCursor = null) => {
            const request = requests(socket, "thread/attachment/list").at(-1);
            assert.deepEqual(request.payload.params, {threadId, limit: 100});
            respond(socket, request, {data, nextCursor});
            await settle();
        };
        try {
            const opened = session.instructionHistory(threadId);
            await list();
            const previous = await opened;
            assert.equal(previous.text, "old");
            assert.equal(previous.key, "11");
            session.resumeThread(threadId, {developerInstructions: edit}, undefined, !resume, previous.id);
            if (resume) {
                const request = requests(socket, "thread/resume").at(-1);
                assert.deepEqual(request.payload.params, {threadId, excludeTurns: true});
                assert.equal(requests(socket, "thread/inject_items").length, 0);
                respond(socket, request, {thread: {id: threadId, status: {type: "idle"}}});
                await settle();
            }
            assert.equal(requests(socket, "thread/resume").length, resumes + Number(Boolean(resume)));
            assert.equal(requests(socket, "thread/unsubscribe").length, 0);
            assert.equal(requests(socket, "thread/attachment/list").length, 2);
            if (failure === "stale") {
                data[0].id = "stale";
            } else if (failure === "active") {
                socket.receive(appserver({method: "thread/status/changed", params: {threadId, status: {type: "active"}}}));
            } else if (failure === "malformed") {
                data[0].identityKey = "01";
            } else if (failure === "full") {
                while (data.length < 100) {
                    data.push({attachmentType: "other"});
                }
            }
            await list(failure === "page" ? "more" : null);

            const inject = requests(socket, "thread/inject_items");
            const changed = edit !== "old" && !["stale", "full", "page", "active", "malformed"].includes(failure);
            assert.equal(inject.length, Number(changed));
            if (changed) {
                assert.deepEqual(inject[0].payload.params, {threadId, items: [{type: "message", role: "developer",
                    content: [{type: "input_text", text: fixture.prefix + edit}]}]});
                if (failure === "inject") {
                    reject(socket, inject[0], "injection rejected");
                } else {
                    respond(socket, inject[0], {});
                }
                await settle();
            }

            const saves = () => requests(socket, "thread/attachment/add");
            assert.equal(saves().length, Number(changed && failure !== "inject"));
            if (saves().length) {
                const params = {threadId, attachmentType, identityKey: "11", payload: edit};
                assert.deepEqual(saves()[0].payload.params, params);
                if (failure === "save") {
                    respond(socket, saves()[0], {outcome: "existing", attachment: {...params, payload: "different"}});
                    await settle();
                    assert.match(session.getSnapshot().notice, /not confirmed/u);
                    const reload = session.instructionHistory(threadId);
                    await list();
                    assert.equal((await reload).unsaved, edit);
                    session.resumeThread(threadId, {developerInstructions: edit}, undefined, true, previous.id);
                    await list();
                    assert.equal(saves().length, 2);
                    assert.equal(requests(socket, "thread/inject_items").length, 1, "only retry the failed save");
                }
                const attachment = {...params, id: "latest"};
                respond(socket, saves().at(-1), {outcome: "created", attachment});
                await settle();
                data.push(attachment);
                const reopened = session.instructionHistory(threadId);
                await list();
                assert.equal((await reopened).text, edit);
            }
            assert.equal(session.threadSubscriptionPhase(threadId), "");
            assert.equal(session.getSnapshot().selectedThreadId, "source");
            assert.ok(session.model.thread("source").turns.get("retained"));
        } finally {
            session.dispose();
        }
    });
}

test("initial developer history is recorded exactly once after the first completed turn", async () => {
    const {session, socket} = await setup();
    try {
        const body = "  Initial text\n";
        session.beginNewThread({workspace: "/tmp", name: "", baseInstructions: "", developerInstructions: body, ephemeral: false});
        const submitted = session.submitPrompt("first");
        const request = requests(socket, "thread/start").at(-1);
        assert.equal(request.payload.params.developerInstructions, fixture.prefix + body);
        respond(socket, request, {thread: {id: "created", cwd: "/tmp", status: {type: "idle"}}});
        await submitted;
        await settle();
        const turn = {id: "first", status: "completed", items: []};
        respond(socket, requests(socket, "turn/start").at(-1), {turn: {...turn, status: "inProgress"}});
        await settle();
        assert.equal(requests(socket, "thread/attachment/add").length, 0);
        for (const id of ["first", "second"]) {
            socket.receive(appserver({method: "turn/completed", params: {threadId: "created", turn: {...turn, id}}}));
            await settle();
        }
        const saves = requests(socket, "thread/attachment/add");
        assert.equal(saves.length, 1);
        assert.deepEqual(saves[0].payload.params, {threadId: "created", attachmentType, identityKey: "1", payload: body});
        assert.equal(requests(socket, "thread/inject_items").length, 0);
    } finally {
        session.dispose();
    }
});
