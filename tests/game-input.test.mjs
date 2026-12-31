import test from 'node:test';
import assert from 'node:assert/strict';
import { inputSender, installInput } from '../web/input.js';

function channels() {
  const make = () => Object.assign(new EventTarget(), {
    readyState: 'open', bufferedAmount: 0, frames: [],
    send(buf) { this.frames.push(new DataView(new Uint8Array(buf).slice().buffer)); },
  });
  const input = make(), mouse = make();
  return { input, mouse, send: inputSender(input, mouse) };
}

const tags = channel => channel.frames.map(frame => frame.getUint8(0));
const mode = enabled => ({ type: 'gameMode', enabled });
const move = (dx, dy) => ({ type: 'gameMove', dx, dy });
const sample = frame => [frame.byteLength, frame.getUint32(1, true), frame.getUint32(5, true),
  frame.getInt32(9, true), frame.getInt32(13, true)];

test('game samples preserve cumulative motion across loss, button barriers and idle', async () => {
  const { input, mouse, send } = channels();
  assert.equal(send(move(1, 2)), false);
  send(mode(true));
  const epoch = input.frames[0].getUint32(2, true);
  assert.notEqual(epoch, 0);
  assert.equal(input.frames[0].byteLength, 6);
  assert.equal(input.frames[0].getUint8(1), 1);
  send(move(-1400, 500));
  mouse.bufferedAmount = 16;
  send(move(20, -800));
  send({ type: 'gameButton', button: 4, down: true });
  assert.deepEqual(tags(mouse), [11]);
  assert.deepEqual(sample(mouse.frames[0]), [17, epoch, 1, -1400, 500]);
  assert.deepEqual(sample(input.frames[1]), [19, epoch, 2, -1380, -300]);
  assert.deepEqual([...new Uint8Array(input.frames[1].buffer, 17)], [4, 1]);
  mouse.bufferedAmount = 0;
  send(move(14, 31));
  await new Promise(resolve => setTimeout(resolve, 55));
  assert.deepEqual(sample(mouse.frames[1]), [17, epoch, 3, -1366, -269]);
  assert.deepEqual(sample(input.frames[2]), [17, epoch, 4, -1366, -269]);
  send(mode(false));
  assert.deepEqual(tags(input), [10, 12, 11, 10]);
  assert.equal(input.frames[3].getUint8(1), 0);
  assert.equal(input.frames[3].getUint32(2, true), epoch);
  send(mode(true));
  send(move(1, -1));
  const next = input.frames[4].getUint32(2, true);
  assert.notEqual(next, epoch);
  assert.deepEqual(sample(mouse.frames[2]), [17, next, 1, 1, -1]);
  send(mode(false));
  assert.deepEqual(tags(input).slice(-2), [11, 10]);
});

test('game mode blocks absolute moves, buttons and hover timers and strips wheel coordinates', async () => {
  const { input, mouse, send } = channels();
  const point = { type: 'pointer', action: 'move', x: 0.45, y: 0.6 };
  send(point);
  send(mode(true));
  send(point);
  send({ ...point, action: 'down', button: 1 });
  send(move(2, 1));
  send({ ...point, type: 'wheel', dy: 40 });
  send({ type: 'key', action: 'down', code: 'KeyW' });
  await new Promise(resolve => setTimeout(resolve, 50));
  assert.deepEqual(tags(mouse), [1, 11]);
  assert.deepEqual(tags(input), [10, 11, 4, 5]);
  assert.equal(input.frames[2].getUint8(2) & 2, 0);
  send(mode(false));
  send(point);
  assert.deepEqual(tags(mouse), [1, 11, 1]);
  send.cancelPending();
});

test('high polling rate alone does not throttle an empty drag channel', t => {
  const { input, send } = channels();
  let now = 100;
  t.mock.method(performance, 'now', () => now);
  const drag = { type: 'pointer', action: 'move', x: 0.5, y: 0.5, buttons: 1 };
  for (let i = 0; i < 41; i++) {
    now++;
    send({ ...drag, x: i / 100 });
  }
  assert.equal(input.frames.length, 21);
  input.bufferedAmount = 1;
  now += 20;
  send(drag);
  assert.equal(input.frames.length, 21);
  send({ ...drag, action: 'up', button: 0, buttons: 0 });
  assert.deepEqual(tags(input).slice(-2), [1, 3]);
});

function viewer(t) {
  const { input, mouse, send } = channels();
  globalThis.window = new EventTarget();
  globalThis.document = Object.assign(new EventTarget(), {
    hasFocus: () => true, getElementById: () => null,
    exitPointerLock() { this.pointerLockElement = null; },
  });
  t.after(() => { delete globalThis.document; delete globalThis.window; });
  const stage = Object.assign(new EventTarget(), { focus() {}, requestPointerLock() {} });
  const button = Object.assign(new EventTarget(), { setAttribute(_, value) { this.pressed = value; } });
  const notices = [];
  installInput({
    stage, send, touchViewer: false, softKeyboard: new EventTarget(), zoom: {},
    gameCapture: {
      button, available: () => true, notify: active => notices.push(active),
      onRelease: () => notices.push('released'),
    },
  });
  const lock = () => {
    document.pointerLockElement = stage;
    document.dispatchEvent(new Event('pointerlockchange'));
  };
  return { input, mouse, stage, button, notices, lock };
}

test('capture requires user action and confirmed lock, retries unsupported raw motion, releases on blur', async t => {
  const { input, mouse, stage, button, notices, lock } = viewer(t);
  const args = [];
  stage.requestPointerLock = async options => {
    args.push(options);
    if (options) throw new DOMException('', 'NotSupportedError');
  };
  button.dispatchEvent(new Event('click'));
  await Promise.resolve();
  assert.deepEqual(args, [{ unadjustedMovement: true }, undefined]);
  assert.deepEqual(tags(input), []);
  lock();
  assert.deepEqual(notices, [true]);
  assert.equal(button.pressed, 'true');
  window.dispatchEvent(Object.assign(new Event('mousemove'), { movementX: -14, movementY: 80 }));
  stage.dispatchEvent(Object.assign(new Event('mousedown'), { button: 0 }));
  stage.dispatchEvent(Object.assign(new Event('keydown'), { key: 'w', code: 'KeyW' }));
  window.dispatchEvent(new Event('blur'));
  assert.deepEqual(notices, [true, 'released']);
  assert.equal(button.pressed, 'false');
  assert.equal(document.pointerLockElement, null);
  assert.deepEqual(tags(mouse), [11]);
  assert.deepEqual(tags(input), [10, 12, 5, 10, 6]);
  assert.deepEqual(sample(input.frames[1]).slice(-2), [-14, 80]);
  lock();
  assert.equal(document.pointerLockElement, null);
  assert.equal(input.frames.length, 5);
});

test('browser unlock, hidden page and channel loss each stop capture without recapture', t => {
  const { input, button, lock } = viewer(t);
  for (const reason of ['unlock', 'hidden', 'close']) {
    button.dispatchEvent(new Event('click'));
    lock();
    assert.equal(button.pressed, 'true');
    if (reason === 'unlock') {
      document.exitPointerLock();
      document.dispatchEvent(new Event('pointerlockchange'));
    } else if (reason === 'hidden') {
      document.hidden = true;
      document.dispatchEvent(new Event('visibilitychange'));
      document.hidden = false;
    } else {
      input.readyState = 'closed';
      input.dispatchEvent(new Event('close'));
    }
    assert.equal(button.pressed, 'false');
    assert.equal(document.pointerLockElement, null);
  }
  assert.deepEqual(input.frames.map(f => f.getUint8(1)), [1, 0, 1, 0, 1]);
});

test('permission denial never retries or starts game input, blur cancels a pending capture', async t => {
  const { input, button, stage, notices, lock } = viewer(t);
  let attempts = 0;
  stage.requestPointerLock = async () => {
    attempts++;
    throw new DOMException('', 'NotAllowedError');
  };
  button.dispatchEvent(new Event('click'));
  await Promise.resolve();
  assert.equal(attempts, 1);
  assert.deepEqual(notices, [false]);
  stage.requestPointerLock = () => {};
  button.dispatchEvent(new Event('click'));
  window.dispatchEvent(new Event('blur'));
  lock();
  assert.equal(document.pointerLockElement, null);
  assert.deepEqual(tags(input), []);
});
