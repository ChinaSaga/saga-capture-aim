// Check the source page and, when supplied, the published copy.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const source = fs.readFileSync(path.join(__dirname, '../web/圣人视觉调校台.html'), 'utf8');
assert.match(source, /id="移动系数面板"/);
assert.doesNotMatch(source, /id="manual-replay"|replay-details|replay-limit|本轮回放|重播本轮/);

if (process.argv[2]) {
    const published = fs.readFileSync(process.argv[2], 'utf8');
    assert.equal(published, source, 'The published control panel must match its source.');
}
console.log('PASS control panel without round replay');
