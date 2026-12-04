import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { runInNewContext } from 'node:vm';

const source = readFileSync(new URL('../src/webview/BridgeBootstrapScript.inl', import.meta.url), 'utf8');
const declaration = source.indexOf('constexpr const wchar_t* kBridgeBootstrapScript');
assert.notEqual(declaration, -1);
const script = [...source.slice(declaration).matchAll(/LR"\(([\s\S]*?)\)"/g)]
    .map(([, part]) => part).join('');

function createBridge() {
    const timers = new Map();
    const messages = [];
    const listeners = new Map();
    let elapsed = 0;
    let nextTimer = 0;
    const window = new EventTarget();
    window.top = window;
    window.chrome = {
        webview: {
            postMessage: message => messages.push(message),
            addEventListener: (type, handler) => listeners.set(type, handler),
        },
    };
    runInNewContext(script, {
        window,
        document: new EventTarget(),
        EventTarget,
        setTimeout(callback, delay) {
            const id = ++nextTimer;
            timers.set(id, { callback, due: elapsed + delay });
            return id;
        },
        clearTimeout: id => timers.delete(id),
    }, { filename: 'BridgeBootstrapScript.inl' });
    return {
        bridge: window.fb2k,
        messages,
        timers,
        advance(ms) {
            elapsed += ms;
            for (const [id, { callback, due }] of timers) {
                if (due <= elapsed) {
                    timers.delete(id);
                    callback();
                }
            }
        },
        respond(id, result) {
            listeners.get('message')({ data: { type: 'response', id, result } });
        },
    };
}

const { bridge, messages, timers, advance, respond } = createBridge();
const scenario = process.argv[2];

switch (scenario) {
    case 'timeout': {
        for (const requestMs of [0, 1.5, Infinity, 2147483648]) {
            assert.throws(() => bridge.setFileDialogTimeout({ requestMs }), { name: 'RangeError' });
        }
        bridge.setFileDialogTimeout({ requestMs: 10 });
        const request = bridge.invoke('dialog.openFile');
        const rejection = assert.rejects(request, {
            code: 'TIMEOUT',
            message: 'Request timeout: dialog.openFile',
        });
        const ordinaryRejection = assert.rejects(bridge.invoke('playback.getState'), { code: 'TIMEOUT' });

        bridge.setFileDialogTimeout({ requestMs: 20000 });
        advance(9);
        assert.equal(bridge._callbacks.size, 2);
        advance(1);
        await rejection;
        respond(messages[0].id, { success: true, canceled: false, filePaths: ['late.flac'] });
        assert.equal(bridge._callbacks.size, 1);
        advance(29989);
        assert.equal(bridge._callbacks.size, 1);
        advance(1);
        await ordinaryRejection;
        assert.equal(timers.size, 0);
        break;
    }
    case 'one-minute': {
        const choices = [
            ['dialog.openFile', { filePaths: ['picked.flac'] }],
            ['dialog.saveFile', { filePath: 'saved.m3u8' }],
            ['dialog.openFolder', { folderPath: 'Music' }],
        ];
        const requests = choices.map(([method]) => bridge.invoke(method));
        const results = Promise.all(requests);
        advance(60000);
        assert.equal(bridge._callbacks.size, 3);
        assert.deepEqual([...timers.values()].map(timer => timer.due), [120000, 120000, 120000]);
        const expected = choices.map(([, path]) => ({ success: true, canceled: false, ...path }));
        expected.forEach((result, index) => respond(messages[index].id, result));
        assert.deepEqual(await results, expected);
        assert.equal(timers.size, 0);
        break;
    }
    case 'outcomes': {
        const canceled = { success: true, canceled: true, filePaths: [] };
        const failed = { success: false, code: 'OPERATION_FAILED', error: 'Dialog failed' };
        bridge.setFileDialogTimeout({ requestMs: 5 });
        const first = bridge.invoke('dialog.openFile');
        const second = bridge.invoke('dialog.openFile');
        respond(messages[0].id, canceled);
        respond(messages[1].id, failed);
        advance(5);
        assert.deepEqual(await first, canceled);
        assert.deepEqual(await second, failed);
        assert.equal(timers.size, 0);
        assert.equal(bridge._callbacks.size, 0);
        break;
    }
    default:
        assert.fail('Unknown bridge test scenario: ' + scenario);
}
