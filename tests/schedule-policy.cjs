const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const assert = require('node:assert/strict');

const root = path.resolve(__dirname, '..');
const ts = require('./lib/deveco-ts.cjs').loadTs();
if (ts === null) {
  console.log('SKIP schedule-policy.cjs: 本机没有 DevEco Studio SDK');
  process.exit(0);
}
const source = fs.readFileSync(path.join(root, 'entry/src/main/ets/core/SchedulePolicy.ets'), 'utf8');
const js = ts.transpileModule(source, {
  compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2021 }
}).outputText;
const moduleExports = {};
vm.runInNewContext(js, { exports: moduleExports });
const { scheduleIsActive, scheduleMinutes } = moduleExports;
const at = (day, hour, minute) => new Date(2026, 5, day, hour, minute, 0, 0);
const monday = 22; // 2026-06-22 is Monday

assert.equal(scheduleMinutes('08:05'), 485);
assert.equal(scheduleMinutes('24:00'), -1);
assert.equal(scheduleMinutes('8:xx'), -1);
assert.equal(scheduleIsActive(at(monday, 8, 0), '08:00', '18:00', '1,2,3,4,5'), true,
  'start is inclusive');
assert.equal(scheduleIsActive(at(monday, 18, 0), '08:00', '18:00', '1,2,3,4,5'), false,
  'stop is exclusive');
assert.equal(scheduleIsActive(at(monday + 1, 12, 0), '08:00', '18:00', '1,2,3,4,5'), true,
  'enabled weekday is active');
assert.equal(scheduleIsActive(at(monday + 5, 12, 0), '08:00', '18:00', '1,2,3,4,5'), false,
  'disabled weekday stays inactive');
assert.equal(scheduleIsActive(at(monday, 23, 59), '22:00', '06:00', '1'), true,
  'overnight interval is active on its start day');
assert.equal(scheduleIsActive(at(monday + 1, 5, 59), '22:00', '06:00', '1'), true,
  'after midnight belongs to previous start day');
assert.equal(scheduleIsActive(at(monday + 1, 6, 0), '22:00', '06:00', '1'), false,
  'overnight stop is exclusive');
assert.equal(scheduleIsActive(at(monday + 1, 5, 59), '22:00', '06:00', '2'), false,
  'overnight continuation does not use the next weekday setting');
assert.equal(scheduleIsActive(at(monday, 12, 0), '08:00', '08:00', '1'), false,
  'equal start and stop is treated as invalid');

const settingsPage = fs.readFileSync(path.join(root, 'entry/src/main/ets/pages/SettingsPage.ets'), 'utf8');
const indexPage = fs.readFileSync(path.join(root, 'entry/src/main/ets/pages/Index.ets'), 'utf8');
assert.equal(settingsPage.includes("switchRow($r('app.string.settings_auto_connect')"), false,
  'settings no longer expose startup auto-connect');
assert.equal(indexPage.includes('await this.autoConnect()'), false,
  'startup path does not connect outside the schedule');
assert.match(indexPage, /else if \(!active && this\.isRunning\)/,
  'schedule turns off any running VPN outside the configured window');
console.log('ALL schedule-policy tests passed');
