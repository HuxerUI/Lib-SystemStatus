import { pathToFileURL } from 'node:url';

const modulePath = process.argv[2];
if (!modulePath) {
  console.error('Usage: node run_web_tests.mjs <path-to-emscripten-mjs>');
  process.exit(2);
}

const listeners = {
  window: new Map(),
  document: new Map(),
  connection: new Map(),
  battery: new Map(),
};

function addListener(bucket, type, fn) {
  if (!bucket.has(type)) bucket.set(type, new Set());
  bucket.get(type).add(fn);
}

function removeListener(bucket, type, fn) {
  if (bucket.has(type)) bucket.get(type).delete(fn);
}

function dispatch(bucket, type) {
  if (!bucket.has(type)) return;
  for (const fn of [...bucket.get(type)]) fn();
}

let wakeLockAcquireCount = 0;
let wakeLockReleaseCount = 0;
let activeSentinel = null;

const batteryMock = {
  charging: true,
  level: 0.8,
  addEventListener: (t, fn) => addListener(listeners.battery, t, fn),
  removeEventListener: (t, fn) => removeListener(listeners.battery, t, fn),
};

const connectionMock = {
  type: 'wifi',
  saveData: false,
  addEventListener: (t, fn) => addListener(listeners.connection, t, fn),
  removeEventListener: (t, fn) => removeListener(listeners.connection, t, fn),
};

globalThis.window = {
  isSecureContext: true,
  addEventListener: (t, fn) => addListener(listeners.window, t, fn),
  removeEventListener: (t, fn) => removeListener(listeners.window, t, fn),
};

globalThis.document = {
  visibilityState: 'visible',
  addEventListener: (t, fn) => addListener(listeners.document, t, fn),
  removeEventListener: (t, fn) => removeListener(listeners.document, t, fn),
};

Object.defineProperty(globalThis, 'navigator', {
  configurable: true,
  value: {
    onLine: true,
    connection: connectionMock,
    getBattery: () => Promise.resolve(batteryMock),
    wakeLock: {
      request: (kind) => {
        if (kind !== 'screen') return Promise.reject(new Error('Unsupported'));
        wakeLockAcquireCount += 1;
        const sentinel = {
          released: false,
          release: () => {
            if (!sentinel.released) {
              sentinel.released = true;
              wakeLockReleaseCount += 1;
            }
            return Promise.resolve();
          },
        };
        activeSentinel = sentinel;
        return Promise.resolve(sentinel);
      },
    },
  },
});

const flushMicrotasks = async () => {
  for (let i = 0; i < 10; ++i) {
    await Promise.resolve();
  }
};

const imported = await import(pathToFileURL(modulePath).href);
const factory = imported.default;
const mod = typeof factory === 'function' ? await factory() : imported;

const settle = async () => {
  for (let i = 0; i < 6; ++i) {
    await flushMicrotasks();
    mod._huxerui_systemstatus_run_web_tests(100);
  }
};

let rc = mod._huxerui_systemstatus_run_web_tests(0);
if (rc !== 0) process.exit(rc);

await settle();
rc = mod._huxerui_systemstatus_run_web_tests(1);
if (rc !== 0) process.exit(rc);
if (wakeLockAcquireCount !== 1) {
  console.error('Expected 1 wakeLock acquire, got', wakeLockAcquireCount);
  process.exit(1);
}

// Simulate tab hidden -> browser releases sentinel -> tab returns visible -> auto re-acquire.
globalThis.document.visibilityState = 'hidden';
await activeSentinel.release();
dispatch(listeners.document, 'visibilitychange');
await flushMicrotasks();

globalThis.document.visibilityState = 'visible';
dispatch(listeners.document, 'visibilitychange');
await flushMicrotasks();
if (wakeLockAcquireCount !== 2) {
  console.error('Expected visibilitychange to re-acquire wakeLock, count =', wakeLockAcquireCount);
  process.exit(1);
}

// Simulate offline & battery discharging transitions.
globalThis.navigator.onLine = false;
dispatch(listeners.window, 'offline');

batteryMock.charging = false;
batteryMock.level = 0.45;
dispatch(listeners.battery, 'chargingchange');
dispatch(listeners.battery, 'levelchange');
await flushMicrotasks();

rc = mod._huxerui_systemstatus_run_web_tests(2);
if (rc !== 0) process.exit(rc);
await flushMicrotasks();

if (wakeLockReleaseCount !== 2) {
  console.error('Expected wakeLock to be released cleanly, releases =', wakeLockReleaseCount);
  process.exit(1);
}

console.log('systemstatus_web_tests passed.');
