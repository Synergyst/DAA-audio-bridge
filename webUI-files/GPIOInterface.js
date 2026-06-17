class GPIOInterface {
    constructor(sendCmdCallback) {
        this.sendCmd = sendCmdCallback;
        this.currentPin = null;
        this.pinStates = {};

        this.leftPins = [
            { id: '54', label: 'GPIO 54', type: 'gpio' }, { id: '19', label: 'GPIO 19', type: 'gpio' },
            { id: null, label: 'GND', type: 'gnd' }, { id: '18', label: 'GPIO 18', type: 'gpio' },
            { id: '17', label: 'GPIO 17', type: 'gpio' }, { id: '16', label: 'GPIO 16', type: 'gpio' },
            { id: '15', label: 'GPIO 15', type: 'gpio' }, { id: null, label: 'GND', type: 'gnd' },
            { id: '14', label: 'GPIO 14', type: 'gpio' }, { id: '6', label: 'GPIO 6', type: 'gpio' },
            { id: '5', label: 'GPIO 5', type: 'gpio' }, { id: '4', label: 'GPIO 4', type: 'gpio' },
            { id: null, label: 'GND', type: 'gnd' }, { id: '3', label: 'GPIO 3', type: 'gpio' },
            { id: '2', label: 'GPIO 2', type: 'gpio' }, { id: '8', label: 'SCL / GPIO 8', type: 'gpio shared' },
            { id: '7', label: 'SDA / GPIO 7', type: 'gpio shared' }, { id: null, label: 'GND', type: 'gnd' },
            { id: '24', label: 'DM / GPIO 24', type: 'gpio shared' }, { id: '25', label: 'DP / GPIO 25', type: 'gpio shared' }
        ];

        this.rightPins = [
            { id: null, label: 'VBUS', type: 'power' }, { id: null, label: 'VSYS', type: 'power' },
            { id: null, label: 'GND', type: 'gnd' }, { id: null, label: 'EN', type: 'sys' },
            { id: null, label: '3V3', type: 'power' }, { id: '20', label: 'GPIO 20', type: 'gpio' },
            { id: '21', label: 'GPIO 21', type: 'gpio' }, { id: null, label: 'GND', type: 'gnd' },
            { id: '22', label: 'GPIO 22', type: 'gpio' }, { id: '23', label: 'GPIO 23', type: 'gpio' },
            { id: null, label: 'RUN', type: 'sys' }, { id: '26', label: 'GPIO 26', type: 'gpio' },
            { id: null, label: 'GND', type: 'gnd' }, { id: '27', label: 'GPIO 27', type: 'gpio' },
            { id: '32', label: 'GPIO 32', type: 'gpio' }, { id: '33', label: 'GPIO 33', type: 'gpio' },
            { id: '46', label: 'GPIO 46', type: 'gpio' }, { id: null, label: 'GND', type: 'gnd' },
            { id: '47', label: 'GPIO 47', type: 'gpio' }, { id: '48', label: 'GPIO 48', type: 'gpio' }
        ];
    }

    render(containerId) {
        const container = document.getElementById(containerId);
        if (!container) return;

        container.innerHTML = `
            <div class="gpio-toolbar">
                <button id="gpio-refresh-all">Refresh All</button>
                <span class="muted">Badges: O/I/~ = mode, 1/0/Z/? = value</span>
            </div>
            <div class="board">
                <div class="connector usb-c">USB-C</div>
                <div class="connector rj45-port">RJ45</div>
                <div class="header left" id="gpio-left-header"></div>
                <div class="header right" id="gpio-right-header"></div>
            </div>
            <div id="gpio-overlay" class="gpio-overlay">
                <div class="gpio-panel">
                    <h2 id="gpio-pin-title">GPIO XX</h2>
                    <div id="gpio-pin-state" class="gpio-state-line">mode=? value=?</div>
                    <div class="control-group">
                        <span>Mode:</span>
                        <div class="btn-group">
                            <button id="btn-gpio-floating">FLOATING</button>
                            <button id="btn-gpio-in">IN</button>
                            <button id="btn-gpio-out">OUT</button>
                        </div>
                    </div>
                    <div class="control-group">
                        <span>Value:</span>
                        <div class="btn-group" id="gpio-val-group">
                            <button id="btn-gpio-low">LOW</button>
                            <button id="btn-gpio-high">HIGH</button>
                        </div>
                    </div>
                    <button id="btn-gpio-refresh">REFRESH PIN</button>
                    <button class="close-btn" id="btn-gpio-close">CLOSE</button>
                </div>
            </div>
        `;

        this.renderPins();
        this.setupEventListeners();
    }

    renderPins() {
        const leftHeader = document.getElementById('gpio-left-header');
        const rightHeader = document.getElementById('gpio-right-header');

        leftHeader.innerHTML = this.leftPins.map(p => `
            <div class="pin ${p.id ? '' : 'no-click'}" data-pin-id="${p.id || ''}">
                <span class="pin-label">${p.label}</span>
                ${this.badgeHtml(p)}
                <div class="pin-dot ${p.type}"></div>
            </div>`).join('');

        rightHeader.innerHTML = this.rightPins.map(p => `
            <div class="pin ${p.id ? '' : 'no-click'}" data-pin-id="${p.id || ''}">
                <div class="pin-dot ${p.type}"></div>
                ${this.badgeHtml(p)}
                <span class="pin-label">${p.label}</span>
            </div>`).join('');
    }

    badgeHtml(p) {
        if (!p.id) return '<span class="gpio-badges"></span>';
        return `<span class="gpio-badges"><span class="gpio-mode-badge" id="gpio-mode-${p.id}">?</span><span class="gpio-value-badge" id="gpio-value-${p.id}">?</span></span>`;
    }

    setupEventListeners() {
        document.querySelectorAll('#gpioContainer .pin:not(.no-click)').forEach(pin => {
            pin.onclick = () => this.openPin(pin.dataset.pinId);
        });
        document.getElementById('btn-gpio-floating').onclick = () => this.setMode('floating');
        document.getElementById('btn-gpio-in').onclick = () => this.setMode('in');
        document.getElementById('btn-gpio-out').onclick = () => this.setMode('out');
        document.getElementById('btn-gpio-low').onclick = () => this.setValue('0');
        document.getElementById('btn-gpio-high').onclick = () => this.setValue('1');
        document.getElementById('btn-gpio-refresh').onclick = () => this.syncPinState();
        document.getElementById('btn-gpio-close').onclick = () => this.closePanel();
        document.getElementById('gpio-refresh-all').onclick = () => this.syncAllPins();
    }

    allPinIds() {
        return [...this.leftPins, ...this.rightPins].filter(p => p.id).map(p => p.id);
    }

    parseState(text) {
        const m = text.match(/GPIO(\d+)\s+mode=(\w+)\s+value=([01Z?])/);
        if (m) return { pin: m[1], mode: m[2], value: m[3] };
        const r = text.match(/GPIO(\d+)\s+value=([01])/);
        if (r) return { pin: r[1], mode: this.pinStates[r[1]]?.mode || 'unknown', value: r[2] };
        return null;
    }

    async openPin(pinId) {
        this.currentPin = pinId;
        document.getElementById('gpio-pin-title').innerText = `GPIO ${pinId}`;
        document.getElementById('gpio-overlay').style.display = 'flex';
        if (!this.pinStates[pinId]) this.pinStates[pinId] = { mode: 'unknown', value: '?' };
        await this.syncPinState();
    }

    closePanel() {
        document.getElementById('gpio-overlay').style.display = 'none';
        this.currentPin = null;
    }

    async syncPinState(pinId = this.currentPin) {
        if (!pinId) return;
        const result = await this.sendCmd(`gpio-state ${pinId}`);
        const state = this.parseState(result);
        if (state) this.applyState(state.pin, state.mode, state.value);
    }

    async syncAllPins() {
        const result = await this.sendCmd('gpio-list');
        for (const line of result.split('\n')) {
            const state = this.parseState(line);
            if (state) this.applyState(state.pin, state.mode, state.value);
        }
        if (this.currentPin) this.updatePanelUI();
    }

    async setMode(mode) {
        if (!this.currentPin) return;
        const result = await this.sendCmd(`gpio-mode ${this.currentPin} ${mode}`);
        const state = this.parseState(result);
        if (state) this.applyState(state.pin, state.mode, state.value);
    }

    async setValue(value) {
        if (!this.currentPin) return;
        const result = await this.sendCmd(`gpio-write ${this.currentPin} ${value}`);
        const state = this.parseState(result);
        if (state) this.applyState(state.pin, state.mode, state.value);
    }

    applyState(pin, mode, value) {
        this.pinStates[pin] = { mode, value };
        this.updatePinBadges(pin);
        if (pin === this.currentPin) this.updatePanelUI();
    }

    updatePinBadges(pin) {
        const state = this.pinStates[pin] || { mode: 'unknown', value: '?' };
        const modeBadge = document.getElementById(`gpio-mode-${pin}`);
        const valueBadge = document.getElementById(`gpio-value-${pin}`);
        if (!modeBadge || !valueBadge) return;

        const modeSymbol = state.mode === 'out' ? 'O' : state.mode === 'in' ? 'I' : state.mode === 'floating' ? '~' : '?';
        modeBadge.textContent = modeSymbol;
        valueBadge.textContent = state.value;
        modeBadge.className = `gpio-mode-badge mode-${state.mode}`;
        valueBadge.className = `gpio-value-badge value-${state.value}`;
    }

    updatePanelUI() {
        const state = this.pinStates[this.currentPin] || { mode: 'unknown', value: '?' };
        document.getElementById('btn-gpio-floating').className = state.mode === 'floating' ? 'active' : '';
        document.getElementById('btn-gpio-in').className = state.mode === 'in' ? 'active' : '';
        document.getElementById('btn-gpio-out').className = state.mode === 'out' ? 'active' : '';
        document.getElementById('btn-gpio-low').className = state.value === '0' ? 'active' : '';
        document.getElementById('btn-gpio-high').className = state.value === '1' ? 'active' : '';
        document.getElementById('gpio-pin-state').textContent = `mode=${state.mode} value=${state.value}`;

        const canWrite = state.mode === 'out' || state.mode === 'unknown';
        for (let btn of document.getElementById('gpio-val-group').getElementsByTagName('button')) {
            btn.style.opacity = canWrite ? '1' : '0.3';
            btn.style.pointerEvents = canWrite ? 'auto' : 'none';
        }
    }
}
