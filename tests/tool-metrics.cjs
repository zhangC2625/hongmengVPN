// 工具页性能指标口径守卫。HarmonyOS 电池传感器返回整机数据，不能标为应用功耗。
const fs = require('node:fs');
const path = require('node:path');
const assert = require('node:assert/strict');
const root = path.resolve(__dirname, '..');
const toolsPage = fs.readFileSync(path.join(root, 'entry/src/main/ets/pages/ToolsPage.ets'), 'utf8');
const logPage = fs.readFileSync(path.join(root, 'entry/src/main/ets/pages/LogPage.ets'), 'utf8');

assert.match(toolsPage, /hidebug\.getPss\(\)/, 'UI 进程内存继续使用系统 PSS 指标');
assert.match(toolsPage, /metricTile\('UI进程内存'/, '内存标签必须限定到 UI 进程');
assert.match(toolsPage, /metricTile\('应用功耗', this\.powerText\)/, '功耗字段必须明确标为应用功耗');
assert.match(toolsPage, /this\.powerText = '不可测'/, '无法获取应用级功耗时必须明确显示不可测');
assert.match(toolsPage, /不含独立 VPN 扩展进程/, '说明必须披露 PSS 不含 VPN 扩展进程');
assert.match(toolsPage, /未提供可归因到 ylsVPN 的功耗数据/, '说明必须披露系统无法提供应用级功耗');
assert.doesNotMatch(toolsPage, /batteryInfo\.nowCurrent|batteryInfo\.voltage/, '不得再用整机电池传感器计算应用功耗');
assert.match(toolsPage, /batteryInfo\.batterySOC/, '仍保留电池电量显示');
assert.match(logPage, /}, 3000\);/, '日志文件轮询降为每 3 秒一次，降低前台读取与唤醒频率');
assert.match(logPage, /clearInterval\(this\.fileTimer\)/, '离开日志页时必须停止日志文件轮询');

console.log('PASS 工具页不把整机传感器误标为应用功耗，并披露进程内存范围');
