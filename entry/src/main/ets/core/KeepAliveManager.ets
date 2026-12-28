import wantAgent, { WantAgent } from '@ohos.app.ability.wantAgent';
import backgroundTaskManager from '@ohos.resourceschedule.backgroundTaskManager';
import common from '@ohos.app.ability.common';
import deviceInfo from '@ohos.deviceInfo';
import BusinessError from '@ohos.base';
import { LogStore } from '../model/Store';
import { shouldHoldTransfer, transferNeedsWarn, TRANSFER_CANCEL_MS } from './KeepAlivePolicy';

/**
 * 传输期长时任务守卫(2026-10-23 保活整改,依据 docs/REA-FLCLASH-KEEPALIVE.md)。
 *
 * 为什么不是"会话级保活":
 *  FlClash 用的是 `BackgroundMode.TASK_KEEPING`,但该模式在 phone/tablet 上**必需**受限 ACL
 *  `ohos.permission.KEEP_BACKGROUND_RUNNING_SYSTEM`(SDK d.ts:non-PC/2-in-1 设备需该 ACL),
 *  个人开发者在 AGC 拿不到 ⇒ 不可复制。
 *  退而用 `DATA_TRANSFER` 也不成立:SDK 明确它是"上传/下载"任务,**进度通知 10 分钟不更新
 *  (且必须是 live view 类型)就会被系统取消**,低速也会被取消
 *  (ContinuousTaskCancelReason.SYSTEM_CANCEL_DATA_TRANSFER_LOW_SPEED=4)。
 *  把 DATA_TRANSFER 当"VPN 会话保活"用,既与申请用途不符(AGC 审核风险),也会 10 分钟后失效。
 *
 * 因此本类只做一件事:**真实数据传输(订阅更新 / Geo 资产下载)期间**短时持有 DATA_TRANSFER,
 * 申请失败不影响业务;传输本身通常几秒~几十秒,远低于 10 分钟取消线;超过 8 分钟会记一条
 * 告警日志(提示后续接 live view 进度通知)。
 *
 * VPN 会话本身的存活靠:VpnExtensionAbility(系统托管,:vpn 进程)+ 常驻通知 + 被杀自愈
 * (core/CrashGuard.ets),这些都不需要额外权限。
 */
const REARM_BACKOFF_GENERAL_MS: number = 3000;
const REARM_BACKOFF_LOW_SPEED_MS: number = 15000;
const WATCHDOG_INTERVAL_MS: number = 60000;
const WATCHDOG_BG_INTERVAL_MS: number = 300000;

export class KeepAliveManager {
  private static context: common.UIAbilityContext | null = null;
  private static active: boolean = false;
  private static reason: string = '';
  private static rearming: boolean = false;
  private static startedAt: number = 0;
  private static warnTimer: number = -1;
  // ---- VPN 会话级守护(借鉴 TunBox UiGuardian: taskKeeping 优先, 201 降级 dataTransfer + 退避重挂) ----
  private static vpnSessionWanted: boolean = false;
  private static vpnTaskActive: boolean = false;
  private static vpnTaskType: string = '';
  private static taskKeepingDenied: boolean = false;
  private static listenersRegistered: boolean = false;
  private static watchdogTimer: number = -1;
  private static earliestRearmAtMs: number = 0;
  private static vpnRearmTimer: number = -1;
  private static vpnEngaging: boolean = false;
  private static inBackground: boolean = false;

  /** 前后台切换时调整守护巡检频率(后台降频至 120s 省电省唤醒)。 */
  static setBackgroundMode(bg: boolean): void {
    if (KeepAliveManager.inBackground === bg) {
      return;
    }
    KeepAliveManager.inBackground = bg;
    if (KeepAliveManager.vpnSessionWanted) {
      KeepAliveManager.stopWatchdog();
      KeepAliveManager.ensureWatchdog();
    }
  }

  /** 由 EntryAbility.onCreate / 页面注入 UIAbilityContext(长时任务只能用 UIAbility 上下文申请)。 */
  static setContext(context: common.UIAbilityContext): void {
    KeepAliveManager.context = context;
  }

  static isTransferActive(): boolean {
    return KeepAliveManager.active;
  }

  static isVpnSessionActive(): boolean {
    return KeepAliveManager.vpnTaskActive;
  }

  /** VPN 已连接时启动会话级保活守护(幂等)。 */
  static async engageVpnSession(): Promise<boolean> {
    KeepAliveManager.vpnSessionWanted = true;
    KeepAliveManager.ensureWatchdog();
    if (KeepAliveManager.vpnTaskActive) {
      return true;
    }
    return KeepAliveManager.applyVpnTaskNow();
  }

  /** VPN 断开或销毁时释放会话级保活守护(幂等)。 */
  static async releaseVpnSession(): Promise<void> {
    KeepAliveManager.vpnSessionWanted = false;
    KeepAliveManager.stopWatchdog();
    if (KeepAliveManager.vpnRearmTimer >= 0) {
      clearTimeout(KeepAliveManager.vpnRearmTimer);
      KeepAliveManager.vpnRearmTimer = -1;
    }
    if (!KeepAliveManager.vpnTaskActive) {
      KeepAliveManager.detachListenersIfIdle();
      return;
    }
    KeepAliveManager.vpnTaskActive = false;
    KeepAliveManager.vpnTaskType = '';
    if (!KeepAliveManager.active && KeepAliveManager.context !== null) {
      try {
        await backgroundTaskManager.stopBackgroundRunning(KeepAliveManager.context);
      } catch (e) {
        LogStore.addLog(`[app] 释放 VPN 保活任务失败: ${KeepAliveManager.errText(e)}`);
      }
    }
    KeepAliveManager.detachListenersIfIdle();
  }

  /** 前台恢复或定时巡检时核对长时任务是否被系统悄悄撤销。 */
  static async checkVpnSessionTask(): Promise<void> {
    if (!KeepAliveManager.vpnSessionWanted || KeepAliveManager.context === null) {
      return;
    }
    try {
      const tasks = await backgroundTaskManager.getAllContinuousTasks(KeepAliveManager.context);
      if (tasks.length > 0) {
        return;
      }
      KeepAliveManager.vpnTaskActive = false;
      KeepAliveManager.vpnTaskType = '';
      if (Date.now() >= KeepAliveManager.earliestRearmAtMs) {
        await KeepAliveManager.applyVpnTaskNow();
      }
    } catch (e) {
      // ignore query failure on older ROMs
    }
  }

  private static ensureListeners(): void {
    if (KeepAliveManager.listenersRegistered) {
      return;
    }
    KeepAliveManager.listenersRegistered = true;
    try {
      backgroundTaskManager.on('continuousTaskCancel', (info: backgroundTaskManager.ContinuousTaskCancelInfo) => {
        const isLowSpeed = info.reason === backgroundTaskManager.ContinuousTaskCancelReason.SYSTEM_CANCEL_DATA_TRANSFER_LOW_SPEED;
        LogStore.addLog(`[app] 长时任务被系统取消(reason=${info.reason})`);
        if (KeepAliveManager.active) {
          KeepAliveManager.onCancelled();
        }
        if (KeepAliveManager.vpnSessionWanted) {
          KeepAliveManager.vpnTaskActive = false;
          KeepAliveManager.vpnTaskType = '';
          KeepAliveManager.scheduleVpnRearm(isLowSpeed ? REARM_BACKOFF_LOW_SPEED_MS : REARM_BACKOFF_GENERAL_MS);
        }
      });
    } catch (e) {
      // ignore
    }
    try {
      backgroundTaskManager.on('continuousTaskSuspend', (info: backgroundTaskManager.ContinuousTaskSuspendInfo) => {
        const isLowSpeed = info.suspendReason === backgroundTaskManager.ContinuousTaskSuspendReason.SYSTEM_SUSPEND_DATA_TRANSFER_LOW_SPEED;
        LogStore.addLog(`[app] 长时任务被系统挂起(reason=${info.suspendReason})`);
        if (KeepAliveManager.vpnSessionWanted && isLowSpeed) {
          KeepAliveManager.earliestRearmAtMs = Math.max(KeepAliveManager.earliestRearmAtMs, Date.now() + REARM_BACKOFF_LOW_SPEED_MS);
        }
      });
    } catch (e) {
      // ignore if unsupported on older API
    }
  }

  private static detachListenersIfIdle(): void {
    if (KeepAliveManager.active || KeepAliveManager.vpnSessionWanted || !KeepAliveManager.listenersRegistered) {
      return;
    }
    KeepAliveManager.listenersRegistered = false;
    try {
      backgroundTaskManager.off('continuousTaskCancel');
    } catch (e) {
      // ignore
    }
    try {
      backgroundTaskManager.off('continuousTaskSuspend');
    } catch (e) {
      // ignore
    }
  }

  private static ensureWatchdog(): void {
    if (KeepAliveManager.watchdogTimer >= 0) {
      return;
    }
    const interval = KeepAliveManager.inBackground ? WATCHDOG_BG_INTERVAL_MS : WATCHDOG_INTERVAL_MS;
    KeepAliveManager.watchdogTimer = setInterval(() => {
      void KeepAliveManager.checkVpnSessionTask();
    }, interval);
  }

  private static stopWatchdog(): void {
    if (KeepAliveManager.watchdogTimer >= 0) {
      clearInterval(KeepAliveManager.watchdogTimer);
      KeepAliveManager.watchdogTimer = -1;
    }
  }

  private static scheduleVpnRearm(backoffMs: number): void {
    const now = Date.now();
    KeepAliveManager.earliestRearmAtMs = Math.max(KeepAliveManager.earliestRearmAtMs, now + backoffMs);
    if (KeepAliveManager.vpnRearmTimer >= 0) {
      return;
    }
    const delay = Math.max(500, KeepAliveManager.earliestRearmAtMs - now);
    KeepAliveManager.vpnRearmTimer = setTimeout(() => {
      KeepAliveManager.vpnRearmTimer = -1;
      if (KeepAliveManager.vpnSessionWanted && !KeepAliveManager.vpnTaskActive) {
        void KeepAliveManager.applyVpnTaskNow();
      }
    }, delay);
  }

  private static async buildAgent(context: common.UIAbilityContext): Promise<WantAgent> {
    return wantAgent.getWantAgent({
      wants: [{ bundleName: context.abilityInfo.bundleName, abilityName: 'EntryAbility' }],
      actionType: wantAgent.OperationType.START_ABILITY,
      requestCode: 1004,
      actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG]
    });
  }

  private static async applyVpnTaskNow(): Promise<boolean> {
    const context = KeepAliveManager.context;
    if (context === null || !KeepAliveManager.vpnSessionWanted || KeepAliveManager.vpnEngaging) {
      return false;
    }
    if (Date.now() < KeepAliveManager.earliestRearmAtMs) {
      return false;
    }
    KeepAliveManager.vpnEngaging = true;
    try {
      KeepAliveManager.ensureListeners();
      const agent = await KeepAliveManager.buildAgent(context);
      if (!KeepAliveManager.taskKeepingDenied) {
        try {
          let apiLevel = 20;
          try {
            apiLevel = deviceInfo.sdkApiVersion;
          } catch (e) {
            apiLevel = 20;
          }
          if (apiLevel >= 21) {
            const req = new backgroundTaskManager.ContinuousTaskRequest();
            req.backgroundTaskModes = [backgroundTaskManager.BackgroundTaskMode.MODE_TASK_KEEPING];
            req.backgroundTaskSubmodes = [backgroundTaskManager.BackgroundTaskSubmode.SUBMODE_NORMAL_NOTIFICATION];
            req.wantAgent = agent;
            await backgroundTaskManager.startBackgroundRunning(context, req);
          } else {
            // HarmonyOS 6.0.0(API 20) 无 ContinuousTaskRequest/MODE_TASK_KEEPING(@since 21),
            // 回退至 BackgroundMode.TASK_KEEPING(@since 9)。
            await backgroundTaskManager.startBackgroundRunning(
              context, backgroundTaskManager.BackgroundMode.TASK_KEEPING, agent);
          }
          KeepAliveManager.vpnTaskActive = true;
          KeepAliveManager.vpnTaskType = 'taskKeeping';
          LogStore.addLog(`[app] VPN 保活已启动: taskKeeping(API=${apiLevel})`);
          return true;
        } catch (e) {
          const be = e as BusinessError;
          if (be !== undefined && be !== null && be.code === 201) {
            KeepAliveManager.taskKeepingDenied = true;
          }
          LogStore.addLog(`[app] taskKeeping 不可用(需 KEEP_BACKGROUND_RUNNING_SYSTEM ACL): ${KeepAliveManager.errText(e)}`);
          return false;
        }
      }
      // 不再用无进度 live view 的 DATA_TRANSFER 冒充 VPN 会话保活:
      // SDK 在 10 分钟无进度更新/低速时会主动取消,反而更易触发系统回收。
      return false;
    } catch (e) {
      LogStore.addLog(`[app] VPN 长时任务申请失败: ${KeepAliveManager.errText(e)}`);
      KeepAliveManager.scheduleVpnRearm(REARM_BACKOFF_GENERAL_MS);
      return false;
    } finally {
      KeepAliveManager.vpnEngaging = false;
    }
  }

  /**
   * 开始一段数据传输:申请 DATA_TRANSFER 长时任务(失败仅记日志,不抛)。
   * @param reason 'subscription' | 'geo'(见 KeepAlivePolicy.TRANSFER_REASONS)
   */
  static async beginTransfer(reason: string): Promise<boolean> {
    if (!shouldHoldTransfer(reason)) {
      LogStore.addLog(`[app] 拒绝为非传输场景申请长时任务: ${reason}(见 docs/REA-FLCLASH-KEEPALIVE.md)`);
      return false;
    }
    if (KeepAliveManager.active) {
      return true;
    }
    const context = KeepAliveManager.context;
    if (context === null) {
      LogStore.addLog('[app] 无 UIAbility 上下文,跳过长时任务申请');
      return false;
    }
    KeepAliveManager.reason = reason;
    const ok = await KeepAliveManager.acquire(context);
    if (ok) {
      KeepAliveManager.active = true;
      KeepAliveManager.startedAt = Date.now();
      KeepAliveManager.armWarnTimer();
    }
    return ok;
  }

  /** 结束数据传输:停告警计时、解除取消监听、释放长时任务。幂等。 */
  static async endTransfer(reason: string = ''): Promise<void> {
    if (!KeepAliveManager.active) {
      return;
    }
    KeepAliveManager.active = false;
    KeepAliveManager.rearming = false;
    if (KeepAliveManager.warnTimer >= 0) {
      clearTimeout(KeepAliveManager.warnTimer);
      KeepAliveManager.warnTimer = -1;
    }
    const elapsed = Date.now() - KeepAliveManager.startedAt;
    const context = KeepAliveManager.context;
    if (context !== null && !KeepAliveManager.vpnTaskActive) {
      try {
        await backgroundTaskManager.stopBackgroundRunning(context);
      } catch (e) {
        LogStore.addLog(`[app] 释放长时任务失败(${reason}): ${e}`);
      }
    }
    KeepAliveManager.detachListenersIfIdle();
    LogStore.addLog(`[app] 长时任务已释放(${reason.length > 0 ? reason : KeepAliveManager.reason},耗时 ${elapsed}ms)`);
    KeepAliveManager.reason = '';
  }

  private static async acquire(context: common.UIAbilityContext): Promise<boolean> {
    try {
      const agent: WantAgent = await KeepAliveManager.buildAgent(context);
      KeepAliveManager.ensureListeners();
      await backgroundTaskManager.startBackgroundRunning(
        context, backgroundTaskManager.BackgroundMode.DATA_TRANSFER, agent);
      LogStore.addLog(`[app] 长时任务已申请: DATA_TRANSFER(${KeepAliveManager.reason},仅传输期)`);
      return true;
    } catch (e) {
      const msg = KeepAliveManager.errText(e);
      LogStore.addLog(`[app] DATA_TRANSFER 长时任务申请失败(不影响传输): ${msg}`);
      KeepAliveManager.detachListenersIfIdle();
      return false;
    }
  }

  /** BusinessError 的 `toString()` 会给 `[object Object]`,这里显式取 code/message 便于真机定因。 */
  private static errText(e: Object): string {
    const be = e as BusinessError;
    if (be !== undefined && be !== null && be.code !== undefined) {
      return `code=${be.code} msg=${be.message}`;
    }
    return e instanceof Error ? e.message : `${e}`;
  }

  /** 传输还在进行就被系统取消 → 1 秒后重挂(FlClash 同语义,但只限传输期)。 */
  private static onCancelled(): void {
    if (!KeepAliveManager.active || KeepAliveManager.rearming) {
      return;
    }
    const context = KeepAliveManager.context;
    if (context === null) {
      return;
    }
    KeepAliveManager.rearming = true;
    setTimeout(() => {
      KeepAliveManager.rearming = false;
      if (!KeepAliveManager.active || KeepAliveManager.context === null) {
        return;
      }
      KeepAliveManager.acquire(context).catch((e: Object) => {
        LogStore.addLog(`[app] 长时任务重挂失败: ${e}`);
      });
    }, 1000);
  }

  /** 8 分钟告警:超过此线说明传输过久,系统 10 分钟无 live view 进度通知就会取消。 */
  private static armWarnTimer(): void {
    if (KeepAliveManager.warnTimer >= 0) {
      clearTimeout(KeepAliveManager.warnTimer);
    }
    KeepAliveManager.warnTimer = setTimeout(() => {
      KeepAliveManager.warnTimer = -1;
      const elapsed = Date.now() - KeepAliveManager.startedAt;
      if (KeepAliveManager.active && transferNeedsWarn(elapsed)) {
        LogStore.addLog(`[app] 传输已持续 ${elapsed}ms,接近系统 ${TRANSFER_CANCEL_MS}ms 取消线;` +
          '若需更长传输,须改接 live view 进度通知(SDK 要求)');
      }
    }, TRANSFER_CANCEL_MS - 120000);
  }
}
