/** 时间段 VPN 策略的纯函数。星期按 ISO 规则表示，周一为 1，周日为 7。 */
export function scheduleMinutes(value: string): number {
  const parts = value.trim().split(':');
  if (parts.length !== 2) { return -1; }
  const hour = Number(parts[0]);
  const minute = Number(parts[1]);
  if (!Number.isInteger(hour) || !Number.isInteger(minute) || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
    return -1;
  }
  return hour * 60 + minute;
}

/** 跨午夜时，凌晨部分归属于前一天开启的时间段。开始时刻包含，结束时刻不包含。 */
export function scheduleIsActive(now: Date, startTime: string, stopTime: string, weekdays: string): boolean {
  const start = scheduleMinutes(startTime);
  const stop = scheduleMinutes(stopTime);
  if (start < 0 || stop < 0 || start === stop) { return false; }
  const weekday = now.getDay() === 0 ? 7 : now.getDay();
  const enabledDays = weekdays.split(',').map((item: string) => Number(item.trim()))
    .filter((item: number) => Number.isInteger(item) && item >= 1 && item <= 7);
  const current = now.getHours() * 60 + now.getMinutes();
  const startDay = start > stop && current < stop ? (weekday === 1 ? 7 : weekday - 1) : weekday;
  if (enabledDays.indexOf(startDay) < 0) { return false; }
  return start < stop ? current >= start && current < stop : current >= start || current < stop;
}
