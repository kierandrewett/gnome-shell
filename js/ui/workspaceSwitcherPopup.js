import Clutter from 'gi://Clutter';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import Meta from 'gi://Meta';
import St from 'gi://St';

import * as Layout from './layout.js';
import * as Main from './main.js';

export const ANIMATION_TIME = 100;
const DISPLAY_TIMEOUT = 600;

export const MonitorWorkspaceSwitcherPopup = GObject.registerClass(
class MonitorWorkspaceSwitcherPopup extends Clutter.Actor {
    constructor(constraint, monitorIndex) {
        super({
            offscreen_redirect: Clutter.OffscreenRedirect.ALWAYS,
            x_expand: true,
            y_expand: true,
            x_align: Clutter.ActorAlign.CENTER,
            y_align: Clutter.ActorAlign.END,
        });
        this.add_constraint(constraint);
        this._monitorIndex = monitorIndex;

        this._list = new St.BoxLayout({
            style_class: 'workspace-switcher',
        });
        this.add_child(this._list);
    }

    _isPerMonitorMode() {
        const workspaceManager = global.workspace_manager;
        // Check property first, fall back to API availability
        if (workspaceManager.per_monitor_workspaces !== undefined)
            return workspaceManager.per_monitor_workspaces;
        // If property undefined, detect by API existence
        return typeof workspaceManager.get_workspaces_for_monitor === 'function';
    }

    redisplay(activeWorkspaceIndex) {
        const workspaceManager = global.workspace_manager;
        const isPerMonitorMode = this._isPerMonitorMode();

        this._list.destroy_all_children();

        let numWorkspaces = workspaceManager.n_workspaces;
        let workspacesToShow = [];

        // In per-monitor mode, show only workspaces for this monitor
        // if (isPerMonitorMode && typeof workspaceManager.get_workspaces_for_monitor === 'function') {
            try {
                const workspacesForMonitor = workspaceManager.get_workspaces_for_monitor(this._monitorIndex);
                if (workspacesForMonitor && workspacesForMonitor.length > 0) {
                    workspacesToShow = workspacesForMonitor.map(ws => ws.index());
                    numWorkspaces = workspacesToShow.length;
                } else {
                    // Fallback: show all workspaces
                    for (let i = 0; i < numWorkspaces; i++)
                        workspacesToShow.push(i);
                }
            } catch (e) {
                // API not available or error, show all workspaces
                logError(e, 'Error getting workspaces for monitor');
                for (let i = 0; i < numWorkspaces; i++)
                    workspacesToShow.push(i);
            }
        // } else {
        //     // Classic mode: show all workspaces
        //     for (let i = 0; i < numWorkspaces; i++)
        //         workspacesToShow.push(i);
        // }

        for (let i = 0; i < numWorkspaces; i++) {
            const indicator = new St.Bin({
                style_class: 'ws-switcher-indicator',
            });

            if (workspacesToShow[i] === activeWorkspaceIndex)
                indicator.add_style_pseudo_class('active');

            this._list.add_child(indicator);
        }
    }
});

export const WorkspaceSwitcherPopup = GObject.registerClass(
class WorkspaceSwitcherPopup extends Clutter.Actor {
    constructor() {
        super();

        this._timeoutId = 0;
        this._currentMonitor = Main.layoutManager.primaryIndex;

        Main.uiGroup.add_child(this);

        this.hide();

        if (Meta.prefs_get_workspaces_only_on_primary()) {
            const constraint = new Layout.MonitorConstraint({primary: true});
            this.add_child(new MonitorWorkspaceSwitcherPopup(constraint, Main.layoutManager.primaryIndex));
        } else {
            const monitors = Main.layoutManager.monitors;
            monitors.forEach((_, index) => {
                const constraint = new Layout.MonitorConstraint({index});
                this.add_child(new MonitorWorkspaceSwitcherPopup(constraint, index));
            });
        }

        const workspaceManager = global.workspace_manager;
        workspaceManager.connectObject(
            'workspace-added', this._redisplayAllPopups.bind(this),
            'workspace-removed', this._redisplayAllPopups.bind(this), this);
        this.connect('destroy', this._onDestroy.bind(this));
    }

    _redisplayAllPopups() {
        const isPerMonitorMode = this.first_child?._isPerMonitorMode?.() || false;

        for (const popup of this) {
            // In per-monitor mode, only show/redisplay the popup for the current monitor
            if (isPerMonitorMode && popup._monitorIndex !== this._currentMonitor) {
                popup.hide();
            } else {
                popup.show();
                popup.redisplay(this._activeWorkspaceIndex);
            }
        }
    }

    display(activeWorkspaceIndex, currentMonitor) {
        this._activeWorkspaceIndex = activeWorkspaceIndex;
        this._currentMonitor = currentMonitor !== undefined ? currentMonitor : Main.layoutManager.primaryIndex;

        if (this._timeoutId !== 0)
            GLib.source_remove(this._timeoutId);
        this._timeoutId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, DISPLAY_TIMEOUT, this._onTimeout.bind(this));
        GLib.Source.set_name_by_id(this._timeoutId, '[gnome-shell] this._onTimeout');

        this._redisplayAllPopups();

        const duration = this.visible ? 0 : ANIMATION_TIME;
        this.show();
        this.opacity = 0;
        this.ease({
            opacity: 255,
            duration,
            mode: Clutter.AnimationMode.EASE_OUT_QUAD,
        });
    }

    _onTimeout() {
        GLib.source_remove(this._timeoutId);
        this._timeoutId = 0;
        this.ease({
            opacity: 0.0,
            duration: ANIMATION_TIME,
            mode: Clutter.AnimationMode.EASE_OUT_QUAD,
            onComplete: () => this.destroy(),
        });
        return GLib.SOURCE_REMOVE;
    }

    _onDestroy() {
        if (this._timeoutId)
            GLib.source_remove(this._timeoutId);
        this._timeoutId = 0;
    }
});
