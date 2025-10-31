import Meta from 'gi://Meta';
import MetaTest from 'gi://MetaTest';
import St from 'gi://St';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as Scripting from 'resource:///org/gnome/shell/ui/scripting.js';

const monitors = [];
let expectedMonitorChanges = 0;
let monitorsChangedEvents = 0;

async function setSingleMonitor(params) {
    const oldMonitors = monitors;
    expectedMonitorChanges += monitors.length;
    monitors.forEach(m => m.destroy());
    monitors.length = 0;

    await Promise.all([
        addMonitor(params),
        ...oldMonitors.map(waitMonitorsChangedEvent),
    ]);
}

async function addMonitor({width, height}) {
    log(`Connecting ${width}x${height} test monitor`);
    const monitor = MetaTest.TestMonitor.new(global.context, width, height, 60.0);
    monitor.width = width;
    monitor.height = height;
    monitors.push(monitor);
    expectedMonitorChanges++;
    await waitMonitorsChangedEvent();
}

function waitMonitorsChangedEvent() {
    const monitorManager = global.backend.get_monitor_manager();
    return new Promise(resolve => {
        const id = monitorManager.connect('monitors-changed', () => {
            monitorManager.disconnect(id);
            resolve();
        });
    });
}

function expectEqual(a, b, desc = null) {
    if (a !== b)
        throw new Error(`${desc ? `${desc} ` : ''}${a} does not match ${b}`);
}

function expect(cmp, desc = null) {
    if (cmp() !== true)
        throw new Error(desc ?? `${cmp} failed`);
}

/**
 * init:
 */
export async function init() {
    const {slowDownFactor} = St.Settings.get();
    St.Settings.get().slowDownFactor = 20;

    Scripting.defineScriptEvent('monitorsChanged', 'Monitors changed');
    const monitorManager = global.backend.get_monitor_manager();
    const monitorsChangedHandlerId = monitorManager.connect('monitors-changed',
        () => {
            console.log('Monitors changed');
            expectEqual(display.get_n_monitors(), monitors.length,
                `Expected ${monitors.length} monitor(s)`);
            monitorsChangedEvents++;
        });

    global.connect('shutdown', () => {
        monitorManager.disconnect(monitorsChangedHandlerId);
        monitors.forEach(m => m.destroy());
        St.Settings.get().slowDownFactor = slowDownFactor;
    });

    const {display} = global;
    expectEqual(display.get_n_monitors(), 0, 'Not running headless');

    let startupCompleted = false;
    const startupCompletedPromise = new Promise(resolve => {
        Main.layoutManager.connect('startup-complete', () => {
            console.log('Startup completed');
            expect(() => !startupCompleted, 'Startup was already completed!');
            startupCompleted = true;
            resolve();
        });
    });

    await setSingleMonitor({width: 1280, height: 720});
    expect(() => !startupCompleted, 'Startup must not be completed yet');

    await Scripting.sleep(10);
    await setSingleMonitor({width: 1440, height: 900});
    expect(() => !startupCompleted, 'Startup must not be completed yet');

    await Scripting.sleep(10);
    await setSingleMonitor({width: 800, height: 600});

    await Scripting.sleep(10);
    await setSingleMonitor({width: 1024, height: 768});

    await Scripting.sleep(10);
    await addMonitor({width: 1440, height: 900});

    await startupCompletedPromise;
}

/**
 * run:
 */
export async function run() {
    await Scripting.sleep(10);
    await addMonitor({width: 800, height: 600});

    await Scripting.sleep(5);
    await addMonitor({width: 600, height: 800});

    await new Promise(resolve => {
        global.compositor.get_laters().add(Meta.LaterType.BEFORE_REDRAW, () => {
            resolve();
            return false;
        });
    });
}

/**
 * finish:
 */
export function finish() {
    expectEqual(monitorsChangedEvents, expectedMonitorChanges, 'Monitor changes');

    const expectedScreenWidth = monitors.reduce((sum, m) => sum + m.width, 0);
    const expectedScreenHeight = monitors.reduce((max, m) => Math.max(max, m.height), 0);
    console.log(`Expecting screen to have size of: ${expectedScreenWidth}x${expectedScreenHeight}`);

    expectEqual(global.stage.width, expectedScreenWidth, 'Stage Width');
    expectEqual(global.stage.height, expectedScreenHeight, 'Stage Height');

    expectEqual(Main.layoutManager.uiGroup.width, expectedScreenWidth, 'UI Group Width');
    expectEqual(Main.layoutManager.uiGroup.height, expectedScreenHeight, 'UI Group Height');
    expectEqual(Main.layoutManager.uiGroup.scaleX, 1, 'UI Group X scale');
    expectEqual(Main.layoutManager.uiGroup.scaleY, 1, 'UI Group Y scale');
    expect(() => Main.layoutManager.uiGroup.visible);
    expect(() => Main.layoutManager.uiGroup.opacity === 255);

    expect(() => global.window_group.get_clip().every(c => c === 0), 'Window group clip');
    expect(() => !Main.layoutManager._coverPane?.visible);

    expectEqual(Main.layoutManager._backgroundGroup.width, expectedScreenWidth, 'UI Group Width');
    expectEqual(Main.layoutManager._backgroundGroup.height, expectedScreenHeight, 'UI Group Height');

    expectEqual(Main.layoutManager.monitors.length, monitors.length, 'Monitors length');
    expectEqual(Main.layoutManager.primaryMonitor, Main.layoutManager.monitors[0], 'Monitors length');
    expectEqual(Main.layoutManager._bgManagers.length, monitors.length, 'Background Managers length');

    for (let i = 0; i < monitors.length; ++i) {
        const monitor = Main.layoutManager.monitors[i];
        expectEqual(monitor.width, monitors[i].width, `Monitor ${i} width`);
        expectEqual(monitor.height, monitors[i].height, `Monitor ${i} height`);

        const {backgroundActor} = Main.layoutManager._bgManagers[i];
        expectEqual(backgroundActor.x, monitor.x, `${backgroundActor} ${i} x`);
        expectEqual(backgroundActor.y, monitor.y, `${backgroundActor} ${i} width`);
        expectEqual(backgroundActor.width, monitor.width, `${backgroundActor} ${i} width`);
        expectEqual(backgroundActor.height, monitor.height, `${backgroundActor} ${i} height`);
        expectEqual(backgroundActor.visible, true, `${backgroundActor} ${i} visible`);
        expectEqual(backgroundActor.opacity, 255, `${backgroundActor} ${i} opacity`);
    }

    expect(() => Main.overview.visible);
    expect(() => Main.layoutManager.overviewGroup.visible);
    expectEqual(Main.layoutManager.overviewGroup.width, expectedScreenWidth, 'Overview width');
    expectEqual(Main.layoutManager.overviewGroup.height, expectedScreenHeight, 'Overview height');

    expect(() => Main.panel.visible);
    expectEqual(Main.panel.x, Main.layoutManager.primaryMonitor.x, 'Panel X coordinate');
    expectEqual(Main.panel.y, Main.layoutManager.primaryMonitor.y, 'Panel Y coordinate');
    expectEqual(Main.panel.width, Main.layoutManager.primaryMonitor.width, 'Panel width');
}
