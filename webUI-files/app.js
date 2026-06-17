const term = document.getElementById('terminal');
const cmd = document.getElementById('cmd');
let ws;

function log(s) {
    term.textContent += s;
    term.scrollTop = term.scrollHeight;
}

async function refreshStatus() {
    try {
        const s = await (await fetch('/api/status')).json();
        document.getElementById('status').innerHTML = `IP <span class="ok">${s.ip}</span> MAC ${s.mac} FS ${s.fs_used}/${s.fs_total}`;
    } catch (e) {
        document.getElementById('status').textContent = 'status unavailable';
    }
}

function connectWS() {
    try {
        ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws/terminal');
        ws.onopen = () => {
            term.textContent = 'WebSocket terminal ready\n';
        };
        ws.onmessage = e => {
            try {
                const m = JSON.parse(e.data);
                if (m.type === 'output') log(m.data);
                else if (m.type === 'exit') log(`\n[exit ${m.code}]\n`);
                else log(e.data + '\n');
            } catch (_) {
                log(e.data + '\n');
            }
        };
        ws.onclose = () => log('\n[websocket closed; using POST fallback]\n');
    } catch (e) {
        log('POST terminal fallback ready\n');
    }
}

async function runCommand() {
    const c = cmd.value;
    log(`\n$ ${c}\n`);
    if (ws && ws.readyState === 1) {
        ws.send(JSON.stringify({ type: 'cmd', line: c }));
    } else {
        log(await (await fetch('/api/terminal/run', { method: 'POST', body: c })).text());
    }
    cmd.value = '';
}

document.getElementById('runCmd').onclick = runCommand;
cmd.onkeydown = e => {
    if (e.key === 'Enter') runCommand();
};
document.getElementById('clearTerm').onclick = () => term.textContent = '';

const modal = document.getElementById('fileManagerModal');
document.getElementById('openFileManager').onclick = () => {
    modal.classList.remove('hidden');
    window.fileManager.mount('/');
};
document.getElementById('closeFileManager').onclick = () => modal.classList.add('hidden');

// GPIO Integration
async function execCmd(c) {
    log(`\n$ ${c}\n`);
    const res = await (await fetch('/api/terminal/run', { method: 'POST', body: c })).text();
    log(res);
    return res;
}

const gpioInterface = new GPIOInterface(execCmd);
gpioInterface.render('gpioContainer');
document.getElementById('openGPIO').onclick = () => document.getElementById('gpioModal').classList.remove('hidden');
document.getElementById('closeGPIO').onclick = () => document.getElementById('gpioModal').classList.add('hidden');

refreshStatus();
setInterval(refreshStatus, 5000);
connectWS();
