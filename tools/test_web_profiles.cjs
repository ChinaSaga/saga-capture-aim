// Run with jsdom on NODE_PATH; exercises the complete production page and handlers.
const {JSDOM, VirtualConsole} = require('jsdom');
const fs = require('node:fs');
const path = require('node:path');
const assert = require('node:assert/strict');
const html = fs.readFileSync(path.join(__dirname, '../web/圣人视觉调校台.html'), 'utf8');
const fixture = {
    目前阵容: 0, 置信度: .55, 交并比: .25, 锁定范围: 256, 中心点范围: 50,
    锁定频率: 100, 延时频率: 200, 移动延时: 5, 自瞄主键: 2, 自瞄副键: 0, 自瞄副键2: 0, 自瞄副键3: 0,
    优先锁定: 1, 其次锁定: 2, 再次锁定: 3, 优先锁定位置: 50, 其次锁定位置: 50, 再次锁定位置: 50,
    准星类别: 0, 移动系数: .618, 开镜时间: 350, 准星扳机: false, 中心扳机: false, 扳机范围: .66,
    开枪间隔: 80, 框内移动: false, 自动截图: false, 吸附常驻: false,
};
fixture.自瞄连续按下=true; fixture.模型名称='测试模型'; fixture.推理引擎=1;
for (let i = 1; i <= 4; ++i) { fixture['准星绑定' + i] = 0; fixture['扳机热键' + i] = 0; }
for (let i = 0; i < 10; ++i) for (const prefix of ['type', 'team1type', 'team2type']) fixture[prefix + i] = false;
async function open(config) {
    const posts = [], errors = [];
    const virtualConsole = new VirtualConsole();
    virtualConsole.on('jsdomError', e => { if (e.type !== 'css-parsing') errors.push(e); });
    const dom = new JSDOM(html, {url: 'http://localhost:18889/', runScripts: 'dangerously', virtualConsole,
        beforeParse(window) {
            Object.assign(window, config);
            window.fetch = async (url, options) => {
                if (options?.method === 'POST' && !options.body.startsWith('获取所有配置名|')) posts.push(options.body);
                return {ok: true, json: async () => String(url).includes('model-catalog')
                    ? {models: [{name: '测试模型', engines: [1]}]} : {采集状态:'正在采集',采集帧数:27,采集已保存:2,采集丢弃数:0,采集文件:'sample.jsonl',预测模型状态:'自动视角补偿 · X 已校准，Y 使用系数'}};
            };
        }});
    await new Promise(resolve => dom.window.addEventListener('load', resolve));
    assert.deepEqual(errors, [], 'Page initialization errors');
    const get = id => dom.window.document.getElementById(id);
    const switchTo = n => get('hotkey-tab-' + n).click();
    const edit = (id, value, event = 'change') => {
        if (get(id).type === 'checkbox') get(id).checked = value;
        else get(id).value = value;
        get(id).dispatchEvent(new dom.window.Event(event, {bubbles: true}));
    };
    const close = async () => {
        // Finish pending mock responses while jsdom still has a document.
        await new Promise(resolve => setImmediate(resolve));
        assert.deepEqual(errors, [], 'Page interaction errors');
        dom.window.close();
    };
    return {dom, posts, get, switchTo, edit, close};
}
(async () => {
    let page = await open(fixture);
    const {dom, posts, get, switchTo, edit} = page;
    assert.equal(posts.length, 0, 'Opening the editor must not write settings');
    assert.equal(get('移动系数说明'), null);
    assert.equal(dom.window.document.querySelector('input[name="moveDelay"]:checked').value, '6', 'Legacy 5 maps to normal six moves');
    assert.equal(get('移动速度上限'), null);
    assert.ok(!/线程外?移动|独立线程|threadMove/.test(html), 'Retired movement toggle and handlers must be absent');
    for (const steps of ['6', '4', '2']) {
        const radio = dom.window.document.querySelector(`input[name="moveDelay"][value="${steps}"]`);
        radio.checked = true;
        radio.dispatchEvent(new dom.window.Event('change'));
        assert.equal(posts.pop(), '移动延时|' + steps);
    }
    assert.equal(get('准星精度'), null);
    assert.equal(get('实际识别精度'), null);
    edit('置信度', '40', 'input');
    assert.equal(posts.pop(), '置信度|0.4', 'Web sends only the unchanged base value');
    assert.equal(get('tabPID移动'), null);
    assert.equal(get('Kp'), null);
    assert.equal(get('Ki'), null);
    assert.equal(get('预测连续次数'), null);
    assert.equal(get('panel-prediction'), null);
    assert.equal(get('X轴预测提前量'), null);
    assert.equal(get('Y轴预测提前量'), null);
    assert.equal(get('卡尔曼预测面板'), null, 'Kalman controls removed');
    assert.equal(get('X轴补偿幅度精调').value, '0', 'Missing X compensation defaults off');
    assert.equal(get('Y轴补偿幅度精调').value, '0', 'Missing Y compensation defaults off');
    assert.equal(get('移动速度补偿'), null, 'Shared slider replaced');
    assert.equal(get('速度补偿面板').querySelectorAll('input[type="range"]').length, 2);
    assert.equal(get('速度补偿面板').closest('#移动系数面板'), get('移动系数面板'), 'Compensation inside coefficient panel');
    assert.equal(get('速度补偿面板').nextElementSibling.querySelector('#移动系数'), get('移动系数'), 'Compensation directly above coefficient input');
    await dom.window.fetchData();
    const rangeOptions = [...get('测距按下').options];
    assert.equal(get('测距按下').value, '0', 'Old config defaults to blank');
    assert.equal(rangeOptions.length, 105, 'Blank plus 104 CAT keyboard keys');
    assert.ok(rangeOptions.every(o => o.value === '0' || (+o.value > 1000 && +o.value <= 1127)), 'Keyboard only');
    edit('测距按下', '1057');
    assert.ok(posts.pop().includes('测距按下|1057'), 'Selected keyboard key sent to server');
    const ids = [...dom.window.document.querySelectorAll('[id]')].map(el => el.id);
    assert.equal(new Set(ids).size, ids.length, 'Duplicate DOM IDs');
    assert.equal(get('panel-target').querySelectorAll('[role="tab"]').length, 0, 'Target section must not have its own tabs');
    const keys = ['自瞄主键', '自瞄副键', '自瞄副键2', '自瞄副键3'];
    for (let group = 1; group <= 3; ++group) {
        const before = posts.length;
        switchTo(group);
        assert.equal(posts.length, before, 'Switching the editor must not activate or overwrite a runtime profile');
        assert.equal(get('heading-target').textContent, '目标锁定' + group);
        assert.equal(get('always-on-row').hidden, group !== 1);
        assert.equal(get('hotkey-profile-content').querySelectorAll('select').length, 4);
        const prefix = group === 1 ? '' : '热键' + group + '_';
        edit('X轴补偿幅度精调', group*10+1);
        assert.equal(posts.at(-1), prefix + 'X轴补偿幅度|' + (group*10+1));
        edit('Y轴补偿幅度', group*20+2, 'input');
        assert.equal(posts.at(-1), prefix + 'Y轴补偿幅度|' + (group*20+2));
        assert.equal(get('X轴补偿幅度').value, String(group*10+1), 'Y edit must not change X');
        edit('移动系数', group / 10, 'input');
        assert.equal(posts.at(-1), prefix + '移动系数|' + group / 10);
        keys.forEach((key, slot) => { edit(key, [1, 2, 5, 6][slot]); assert.equal(posts.at(-1), prefix + key + '|' + [1, 2, 5, 6][slot]); });
        edit('优先锁定', group + 3);
        assert.equal(posts.at(-1), prefix + '优先锁定|' + (group + 3));
        get('优先锁定').closest('.control-row').querySelector('button').click();
        assert.equal(posts.at(-1), prefix + '优先锁定|' + (group + 4));
        edit('优先锁定位置精调', group * 20);
        assert.equal(posts.at(-1), prefix + '优先锁定位置|' + group * 20);
        edit('锁定范围', group * 100, 'input');
        edit('中心点范围精调', group * 10);
        edit('框内移动', group === 2);
        assert.equal(posts.at(-1), prefix + '框内移动|' + (group === 2));
    }
    const expectedPosts = posts.length;
    for (let group = 1; group <= 3; ++group) {
        switchTo(group);
        assert.equal(get('移动系数').value, String(group / 10));
        assert.equal(get('X轴补偿幅度精调').value, String(group*10+1));
        assert.equal(get('Y轴补偿幅度精调').value, String(group*20+2));
        assert.equal(get('补偿配置组显示').textContent, '热键配置 ' + group);
        assert.equal(get('移动系数组标题').textContent, '移动系数');
        assert.equal(get('优先锁定').value, String(group + 4));
        assert.equal(get('优先锁定位置精调').value, String(group * 20));
        assert.equal(get('优先锁定位置显示').textContent, String(group * 20));
        assert.equal(get('锁定范围精调').value, String(group * 100));
        assert.equal(get('中心点范围').value, String(group * 10));
        assert.equal(get('框内移动').checked, group === 2);
    }
    assert.equal(posts.length, expectedPosts);
    get('hotkey-tab-3').dispatchEvent(new dom.window.KeyboardEvent('keydown', {key: 'ArrowRight', bubbles: true}));
    assert.equal(get('heading-target').textContent, '目标锁定1');
    assert.equal(dom.window.document.activeElement.id, 'hotkey-tab-1');
    edit('吸附常驻', true);
    switchTo(2); switchTo(1);
    assert(get('吸附常驻').checked);
    const saved = {...fixture, 测距按下: 1057};
    for (const post of posts) { const [key, value] = post.split('|'); saved[key] = value === 'true' ? true : value === 'false' ? false : Number(value); }
    await page.close();
    page = await open(saved);
    assert.equal(page.get('测距按下').value, '1057', 'Saved CAT keyboard selection restored');
    for (let group = 1; group <= 3; ++group) {
        page.switchTo(group);
        assert.equal(page.get('移动系数').value, String(group / 10));
        assert.equal(page.get('X轴补偿幅度精调').value, String(group*10+1));
        assert.equal(page.get('Y轴补偿幅度精调').value, String(group*20+2));
        assert.equal(page.get('优先锁定').value, String(group + 4));
        assert.equal(page.get('优先锁定位置精调').value, String(group * 20));
    }
    assert.equal(page.posts.length, 0, 'Reloading persisted profiles must be read-only');
    await page.close();
    page = await open({...fixture, 移动速度补偿:35, X轴补偿幅度:0,
        热键2_移动速度补偿:65, 热键2_Y轴补偿幅度:80, 热键3_移动速度补偿:20});
    for (const [index, values] of [[0,[0,35]], [1,[65,80]], [2,[20,20]]]) {
        page.switchTo(index+1);
        assert.equal(page.get('X轴补偿幅度精调').value, String(values[0]));
        assert.equal(page.get('Y轴补偿幅度精调').value, String(values[1]));
    }
    assert.equal(page.posts.length, 0, 'Legacy axis migration must not write on navigation');
    await page.close();
    for (const legacy of [true, false]) {
        page = await open({...fixture, 线程移动: legacy, 框内移动: !legacy, 自动截图: !legacy});
        assert.equal(page.get('线程移动'), null);
        assert.equal(page.get('框内移动').checked, !legacy);
        assert.equal(page.get('自动截图').checked, !legacy);
        page.switchTo(2);
        page.edit('框内移动', legacy);
        page.edit('自动截图', legacy);
        assert.deepEqual(page.posts, ['热键2_框内移动|' + legacy, '自动截图|' + legacy],
            'Legacy movement values must not be resent or alter adjacent settings');
        await page.close();
    }
    console.log('PASS full-page initialization, retired movement setting, 3 linked pages, independent keys/targets, fine controls, persistence, keyboard tabs and no writes on navigation');
})().catch(error => {console.error(error); process.exit(1);});
