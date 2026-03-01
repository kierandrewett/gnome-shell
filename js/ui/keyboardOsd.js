import Gio from 'gi://Gio';
import GObject from 'gi://GObject';

import * as Main from './main.js';

export const KeyboardOsdManager = GObject.registerClass(
    class KeyboardOsdManager extends GObject.Object {
        constructor() {
            super();

            const backend = global.stage.context.get_backend();
            const seat = backend.get_default_seat();
            this._keymap = seat.get_keymap();

            this._capsLockState = this._keymap.get_caps_lock_state();
            this._numLockState = this._keymap.get_num_lock_state();

            this._keymap.connectObject('state-changed',
                () => this._onStateChanged(), this);
        }

        _onStateChanged() {
            const capsLockState = this._keymap.get_caps_lock_state();
            if (this._capsLockState !== capsLockState) {
                this._capsLockState = capsLockState;
                this._showOsd(
                    'osk-caps-lock-symbolic',
                    capsLockState ? _('Caps Lock Enabled') : _('Caps Lock Disabled')
                );
            }

            const numLockState = this._keymap.get_num_lock_state();
            if (this._numLockState !== numLockState) {
                this._numLockState = numLockState;

                const numLockIcon = numLockState ? 'num-lock-on-symbolic' : 'num-lock-off-symbolic';
                const numLockLabel = numLockState ? _('Num Lock Enabled') : _('Num Lock Disabled');

                this._showOsd(numLockIcon, numLockLabel);
            }
        }

        _showOsd(iconName, label) {
            const icon = new Gio.ThemedIcon({name: iconName});
            Main.osdWindowManager.showAll(icon, label, null, null);
        }
    });
