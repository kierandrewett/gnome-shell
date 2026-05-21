// -*- mode: js; js-indent-level: 4; indent-tabs-mode: nil -*-
/* exported Indicator */

import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import GUdev from 'gi://GUdev';

import * as PopupMenu from '../popupMenu.js';
import {Slider} from '../slider.js';
import {QuickMenuToggle, SystemIndicator} from '../quickSettings.js';
import * as LoginManager from '../../misc/loginManager.js';

const _AUTO_TURN_OFF_FLASHLIGHT_TIMEOUT = 5 * 60;

const SliderItem = GObject.registerClass({
    Properties: {
        'value': GObject.ParamSpec.double(
            'value', '', '',
            GObject.ParamFlags.READWRITE,
            0, 1, 0),
    },
}, class SliderItem extends PopupMenu.PopupBaseMenuItem {
    constructor() {
        super({
            activate: false,
        });

        this._slider = new Slider(0);

        this._sliderChangedId = this._slider.connect('notify::value',
            () => this.notify('value'));
        this._slider.accessible_name = _('Flashlight Brightness');

        this.add_child(this._slider);
    }

    get value() {
        return this._slider.value;
    }

    set value(value) {
        value = Math.max(Math.min(value, 1), 0);

        if (this.value === value)
            return;

        this._slider.block_signal_handler(this._sliderChangedId);
        this._slider.value = value;
        this._slider.unblock_signal_handler(this._sliderChangedId);

        this.notify('value');
    }
});

const FlashlightToggle = GObject.registerClass(
class FlashlightToggle extends QuickMenuToggle {
    _init() {
        super._init({
            title: _('Flashlight'),
            iconName: 'flashlight-symbolic',
        });

        this._autoFlashlightOffTimeoutId = 0;

        this._torches = [];
        this._currentTorch = null;

        this._loginSession = null;
        this._getLoginSession().catch(logError);

        this.connect('clicked', () => {
            this._brightnessSlider.value = this.checked ? 0.0 : 1.0;
        });

        this._brightnessSlider = new SliderItem();

        this._brightnessSlider.connect('notify::value', () => this._syncTorchState().catch(logError));

        this.menu.addMenuItem(this._brightnessSlider);

        this._udevClient = GUdev.Client.new(['leds']);

        this._udevClient.connect('uevent', () => this._syncTorchList());
        this._syncTorchList();
    }

    async _getLoginSession() {
        this._loginSession = await LoginManager.getLoginManager().getCurrentSessionProxy();
    }

    _syncTorchList() {
        this._torches = [];
        this._currentTorch = null;

        try {
            const udevEnumerator = GUdev.Enumerator.new(this._udevClient);

            udevEnumerator.add_match_subsystem('leds');
            udevEnumerator.add_match_name('*:torch');
            udevEnumerator.add_match_name('*:flash');

            this._torches = udevEnumerator.execute();
            if (this._torches.length > 0)
                this._currentTorch = this._torches[0];
        } catch (error) {
            logError(error);
        }

        let anyFlashlightOn = this._torches.some(torch => {
            return torch.get_sysfs_attr_as_int('brightness') > 0;
        });

        if (this._currentTorch !== null) {
            const maxBrightness = this._currentTorch.get_sysfs_attr_as_int('max_brightness');
            const brightness = this._currentTorch.get_sysfs_attr_as_int('brightness');
            if (Math.floor(this._brightnessSlider.value * maxBrightness) !== brightness)
                this._brightnessSlider.value = brightness / maxBrightness;
        }

        this._updateFlashlightTimeout(anyFlashlightOn);

        this.checked = anyFlashlightOn;
        this.menuEnabled = this._torches.length > 0;
        this.visible = this._torches.length > 0;
    }

    async _syncTorchState() {
        await Promise.all(this._torches.map(torch => {
            const deviceName = torch.get_name();
            const maxBrightness = torch.get_sysfs_attr_as_int('max_brightness');
            let newBrightness = 0;

            if (torch === this._currentTorch)
                newBrightness = Math.floor(this._brightnessSlider.value * maxBrightness);

            return this._loginSession?.SetBrightnessAsync('leds', deviceName, newBrightness);
        }));
        this._syncTorchList();
    }

    _updateFlashlightTimeout(anyFlashlightOn) {
        if (this._autoFlashlightOffTimeoutId !== 0) {
            GLib.source_remove(this._autoFlashlightOffTimeoutId);
            this._autoFlashlightOffTimeoutId = 0;
        }

        if (!anyFlashlightOn)
            return;

        this._autoFlashlightOffTimeoutId = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, _AUTO_TURN_OFF_FLASHLIGHT_TIMEOUT, () => {
            this._brightnessSlider.value = 0;

            this._autoFlashlightOffTimeoutId = 0;
            return GLib.SOURCE_REMOVE;
        });
    }
});

export const Indicator = GObject.registerClass(
class Indicator extends SystemIndicator {
    _init() {
        super._init();

        this.quickSettingsItems.push(new FlashlightToggle());
    }
});
