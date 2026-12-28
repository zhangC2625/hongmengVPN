import common from '@ohos.app.ability.common';
import router from '@ohos.router';
import promptAction from '@ohos.promptAction';
import picker from '@ohos.file.picker';
import fs from '@ohos.file.fs';
import util from '@ohos.util';
import { UiSpec } from '../common/UiSpec';
import { pressLightEffect } from '../common/Effects';
import { initStore, resetAllData, LogStore, readPrefString, writePrefString } from '../model/Store';
import {
  publishVpnCommand, subscribeVpnProbeStats, unsubscribeVpnProbeStats, VpnCommand
} from '../core/VpnIpc';
import { exportBackup, importBackup, BackupRestoreResult } from '../core/Backup';
import { isEncryptedBackup } from '../core/BackupCrypto';
import { VpnService } from '../core/VpnService';
import { stunTest, StunResult } from '../utils/StunTester';
import bundleManager from '@ohos.bundle.bundleManager';
import deviceInfo from '@ohos.deviceInfo';
import appManager from '@ohos.app.ability.appManager';
import hidebug from '@ohos.hidebug';
import batteryInfo from '@ohos.batteryInfo';
import { setClipboardText } from '../utils/ClipboardHelper';
import { DiagnosticsInput, buildDiagnosticsPackage } from '../core/Diagnostics';
import { ConfigRepository } from '../core/ConfigRepository';
import { RuleSetRepository } from '../core/RuleSetRepository';
import { listSubs, SubInfo } from '../core/Subscriptions';
import { loadProfiles } from '../model/Store';

/**
 * 工具页(对齐 NekoBoxForAndroid ToolsFragment):
 * NAT 行为发现(STUN 测试)+ 恢复出厂设置。
 */
@Component
export struct ToolsPage {
  @State stunServer: string = 'stun.cloudflare.com:3478';
  @State stunTesting: boolean = false;
  @State stunResult: StunResult | null = null;
  @State resetting: boolean = false;
  @State backupFileBusy: boolean = false;
  @State backupPassword: string = '';
  /** 'export' | 'import' —— 同一个口令弹窗两种用途 */
  @State backupPwdMode: string = 'export';
  @State memoryText: string = '—';
  @State vpnMemoryText: string = '—';
  @State vpnActiveConnsText: string = '0';
  @State coreBackendText: string = 'native-cpp';
  @State obfsKeyword: string = 'dingding';
  @State obfsMatchedText: string = '0 B';
  @State obfsMatchedDetail: string = '↑ 0 B · ↓ 0 B';
  @State obfsUnmatchedText: string = '0 B';
  @State obfsUnmatchedDetail: string = '↑ 0 B · ↓ 0 B';
  @State obfsDirectText: string = '0 B';
  @State obfsSessionDetail: string = '';
  @State obfsNodeSummary: string = '';
  @State probeUpdatedText: string = '';
  @State powerText: string = '—';
  @State batteryText: string = '—';
  @State metricsLoading: boolean = false;
  private pendingRestoreText: string = '';
  private backupPwdDialog: CustomDialogController = new CustomDialogController({
    builder: BackupPasswordDialog({
      password: $backupPassword,
      mode: $backupPwdMode,
      onConfirm: () => {
        void this.onBackupPasswordConfirmed();
      }
    }),
    autoCancel: true
  });
  /** 当前被按下的元素 key(测速 / 备份恢复四颗 / 恢复出厂):"按下才亮"靠它逐颗判断 */
  @State litKey: string = '';
  private context: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
  onOpenDrawer: () => void = () => {};

  aboutToAppear(): void {
    // 必须等 CommonEvent 订阅真正就绪后再发首次 queryProbeStats,否则回执会在订阅前丢失
    subscribeVpnProbeStats((payloadJson: string) => {
      this.applyProbeStatsJson(payloadJson);
    }, () => {
      this.sendProbeCommand('queryProbeStats');
    });
    void this.loadObfsKeyword();
    void this.loadSavedObfsHistory();
    void this.refreshDeviceMetrics();
  }

  private async loadSavedObfsHistory(): Promise<void> {
    try {
      const raw = await readPrefString('obfs_traffic_history', '');
      if (raw.length === 0) {
        return;
      }
      const obj = JSON.parse(raw) as Record<string, Object>;
      const mUp = Number(obj['matchedUp'] ?? 0);
      const mDown = Number(obj['matchedDown'] ?? 0);
      const uUp = Number(obj['unmatchedUp'] ?? 0);
      const uDown = Number(obj['unmatchedDown'] ?? 0);
      const dUp = Number(obj['directUp'] ?? 0);
      const dDown = Number(obj['directDown'] ?? 0);
      this.obfsMatchedText = this.formatBytes(mUp + mDown);
      this.obfsMatchedDetail = `↑ ${this.formatBytes(mUp)} · ↓ ${this.formatBytes(mDown)}`;
      this.obfsUnmatchedText = this.formatBytes(uUp + uDown);
      this.obfsUnmatchedDetail = `↑ ${this.formatBytes(uUp)} · ↓ ${this.formatBytes(uDown)}`;
      this.obfsDirectText = this.formatBytes(dUp + dDown);
    } catch (e) {
      // ignore
    }
  }

  private async clearObfsTraffic(): Promise<void> {
    this.obfsMatchedText = '0 B';
    this.obfsMatchedDetail = '↑ 0 B · ↓ 0 B';
    this.obfsUnmatchedText = '0 B';
    this.obfsUnmatchedDetail = '↑ 0 B · ↓ 0 B';
    this.obfsDirectText = '0 B';
    this.obfsSessionDetail = '';
    try {
      await writePrefString('obfs_traffic_history', JSON.stringify({
        'matchedUp': 0, 'matchedDown': 0,
        'unmatchedUp': 0, 'unmatchedDown': 0,
        'directUp': 0, 'directDown': 0
      }));
    } catch (e) {
      // ignore
    }
    this.sendProbeCommand('resetObfsTraffic');
  }

  aboutToDisappear(): void {
    unsubscribeVpnProbeStats();
  }

  private async loadObfsKeyword(): Promise<void> {
    try {
      const saved = await readPrefString('obfs_probe_keyword', 'dingding');
      this.obfsKeyword = saved;
    } catch (e) {
      // keep default
    }
  }

  private formatBytes(bytes: number): string {
    const n = Number.isFinite(bytes) && bytes > 0 ? bytes : 0;
    if (n < 1024) {
      return `${Math.floor(n)} B`;
    }
    if (n < 1024 * 1024) {
      return `${(n / 1024).toFixed(1)} KiB`;
    }
    if (n < 1024 * 1024 * 1024) {
      return `${(n / (1024 * 1024)).toFixed(2)} MiB`;
    }
    return `${(n / (1024 * 1024 * 1024)).toFixed(2)} GiB`;
  }

  private applyProbeStatsJson(payloadJson: string): void {
    try {
      const root = JSON.parse(payloadJson) as Record<string, Object>;
      const backend = `${root['backend'] ?? ''}`;
      if (backend.length > 0) {
        this.coreBackendText = backend;
      }
      const mem = root['memory'] as Record<string, Object> | undefined;
      if (mem !== undefined && mem !== null) {
        const pssKb = Number(mem['pssKb'] ?? 0);
        const rssKb = Number(mem['rssKb'] ?? 0);
        const conns = Number(mem['activeConns'] ?? 0);
        if (pssKb > 0) {
          this.vpnMemoryText = `${(pssKb / 1024).toFixed(1)} MiB`;
        } else if (rssKb > 0) {
          this.vpnMemoryText = `${(rssKb / 1024).toFixed(1)} MiB`;
        } else {
          this.vpnMemoryText = '—';
        }
        this.vpnActiveConnsText = `${Math.max(0, Math.floor(conns))}`;
        const cpuRaw = mem['cpuPct'];
        if (cpuRaw !== undefined && Number.isFinite(Number(cpuRaw))) {
          this.powerText = `${Number(cpuRaw).toFixed(1)}%`;
        }
      }
      const traffic = root['traffic'] as Record<string, Object> | undefined;
      if (traffic !== undefined && traffic !== null) {
        const mUp = Number(traffic['matchedUp'] ?? 0);
        const mDown = Number(traffic['matchedDown'] ?? 0);
        const uUp = Number(traffic['unmatchedUp'] ?? 0);
        const uDown = Number(traffic['unmatchedDown'] ?? 0);
        const dUp = Number(traffic['directUp'] ?? 0);
        const dDown = Number(traffic['directDown'] ?? 0);
        this.obfsMatchedText = this.formatBytes(mUp + mDown);
        this.obfsMatchedDetail = `↑ ${this.formatBytes(mUp)} · ↓ ${this.formatBytes(mDown)}`;
        this.obfsUnmatchedText = this.formatBytes(uUp + uDown);
        this.obfsUnmatchedDetail = `↑ ${this.formatBytes(uUp)} · ↓ ${this.formatBytes(uDown)}`;
        this.obfsDirectText = this.formatBytes(dUp + dDown);
        if (traffic['sessionMatchedUp'] !== undefined || traffic['sessionMatchedDown'] !== undefined) {
          const smUp = Number(traffic['sessionMatchedUp'] ?? 0);
          const smDown = Number(traffic['sessionMatchedDown'] ?? 0);
          const suUp = Number(traffic['sessionUnmatchedUp'] ?? 0);
          const suDown = Number(traffic['sessionUnmatchedDown'] ?? 0);
          this.obfsSessionDetail =
            `本次会话: 混淆 ${this.formatBytes(smUp + smDown)} · 非混淆 ${this.formatBytes(suUp + suDown)}`;
        }
        const transport = `${traffic['activeTransport'] ?? ''}`;
        if (transport.length > 0) {
          const target = `${traffic['activeObfsTarget'] ?? ''}`;
          const isIp = traffic['activeServerIsIp'] === true;
          const strict = traffic['strictAllObfs'] === true;
          const port = Number(traffic['activePort'] ?? 0);
          const hasHost = traffic['activeHasHost'] === true;
          const hasUa = traffic['activeHasUa'] === true;
          const httpMethod = `${traffic['activeHttpMethod'] ?? ''}`;
          const obfsTag = target.length > 0 ? target : '未配置显式混淆字段';
          const dnsHint = isIp ? 'IP(零DNS)' : '域名(首连DNS)';
          const risks: Array<string> = [];
          if (transport === 'hysteria2') {
            risks.push('UDP/QUIC');
          } else if (transport === 'tcp') {
            risks.push('裸TCP');
          } else {
            if (traffic['activeHasHost'] !== undefined && !hasHost) {
              risks.push('缺Host');
            }
            if (traffic['activeHasUa'] !== undefined && !hasUa) {
              risks.push('缺UA');
            }
            if (transport === 'http' && (httpMethod.length === 0 || httpMethod === 'POST')) {
              risks.push('HTTP-POST');
            }
          }
          if (port > 0 && port !== 80 && port !== 8080 && port !== 443) {
            risks.push(`端口${port}`);
          }
          const uaTag = traffic['activeHasUa'] === undefined ? '' : (hasUa ? ' · UA已填' : ' · 无UA');
          const portTag = port > 0 ? `:${port}` : '';
          const riskTag = risks.length > 0 ? ` · ⚠跳点风险(${risks.join('/')})` : ' · 体检OK';
          this.obfsNodeSummary =
            `当前节点: ${transport}${portTag} · ${obfsTag}${uaTag} · ${strict ? '严格全混淆已开' : '标准模式'} · ${dnsHint}${riskTag}`;
        }
      }
      const now = new Date();
      const pad = (v: number): string => v < 10 ? `0${v}` : `${v}`;
      this.probeUpdatedText = `已更新 ${pad(now.getHours())}:${pad(now.getMinutes())}:${pad(now.getSeconds())}`;
    } catch (e) {
      // ignore malformed snapshot
    }
  }

  private sendProbeCommand(cmdName: string, keyword: string = ''): void {
    const cmd = new VpnCommand();
    cmd.cmd = cmdName;
    if (keyword.length > 0 || cmdName === 'setObfsKeyword') {
      cmd.extra['keyword'] = keyword;
    }
    publishVpnCommand(cmd);
  }

  private async applyObfsKeyword(): Promise<void> {
    const kw = this.obfsKeyword.trim();
    this.obfsKeyword = kw;
    try {
      await writePrefString('obfs_probe_keyword', kw);
    } catch (e) {
      // ignore
    }
    this.sendProbeCommand('setObfsKeyword', kw);
  }

  private async refreshDeviceMetrics(): Promise<void> {
    if (this.metricsLoading) {
      return;
    }
    this.metricsLoading = true;
    try {
      const pssKb: number = Number(hidebug.getPss());
      this.memoryText = Number.isFinite(pssKb) ? `${(pssKb / 1024).toFixed(1)} MiB` : '—';
    } catch (e) {
      this.memoryText = '—';
    }
    this.sendProbeCommand('queryProbeStats');
    try {
      const soc: number = Number(batteryInfo.batterySOC);
      this.batteryText = Number.isFinite(soc) && soc >= 0 ? `${soc}%` : '—';
    } catch (e) {
      this.batteryText = '—';
    }
    this.metricsLoading = false;
  }

  private backupFileName(): string {
    const date = new Date();
    const pad = (value: number): string => value < 10 ? `0${value}` : `${value}`;
    return `ylsvpn-backup-${date.getFullYear()}${pad(date.getMonth() + 1)}${pad(date.getDate())}-${pad(date.getHours())}${pad(date.getMinutes())}${pad(date.getSeconds())}.json`;
  }

  private restoreSummary(result: BackupRestoreResult): ResourceStr {
    return result.stoppedVpn
      ? $r('app.string.backup_restore_summary_stopped', result.profiles, result.groups,
        result.subscriptions, result.routeRules, result.remoteRuleSets)
      : $r('app.string.backup_restore_summary', result.profiles, result.groups,
        result.subscriptions, result.routeRules, result.remoteRuleSets);
  }

  private backupErrorText(msg: string): ResourceStr {
    if (msg === 'backup_invalid_json') {
      return $r('app.string.backup_invalid_json');
    }
    if (msg === 'backup_bad_format') {
      return $r('app.string.backup_bad_format');
    }
    if (msg.startsWith('backup_unsupported_version:')) {
      return $r('app.string.backup_unsupported_version', Number(msg.substring('backup_unsupported_version:'.length)) || 0);
    }
    if (msg === 'backup_restore_busy') {
      return $r('app.string.backup_restore_busy');
    }
    if (msg === 'backup_vpn_disconnect_timeout') {
      return $r('app.string.backup_vpn_disconnect_timeout');
    }
    if (msg === 'backup_restore_rolled_back') {
      return $r('app.string.backup_restore_rolled_back');
    }
    if (msg.startsWith('backup_rollback_failed:')) {
      return $r('app.string.backup_rollback_failed', msg.substring('backup_rollback_failed:'.length));
    }
    if (msg === 'backup_file_empty') {
      return $r('app.string.backup_file_empty');
    }
    if (msg === 'backup_file_too_large') {
      return $r('app.string.backup_file_too_large');
    }
    if (msg === 'backup_file_incomplete') {
      return $r('app.string.backup_file_incomplete');
    }
    if (msg === 'backup_encrypted_needs_password') {
      return $r('app.string.backup_encrypted_needs_password');
    }
    if (msg === 'backup_crypto_bad_password') {
      return $r('app.string.backup_crypto_bad_password');
    }
    if (msg === 'backup_password_too_short') {
      return $r('app.string.backup_password_too_short');
    }
    if (msg === 'backup_crypto_unsupported') {
      return $r('app.string.backup_crypto_unsupported');
    }
    return $r('app.string.backup_op_failed', msg);
  }

  private sleep(ms: number): Promise<void> {
    return new Promise<void>((resolve: () => void) => setTimeout(resolve, ms));
  }

  private async prepareForRestore(): Promise<boolean> {
    const running: boolean = AppStorage.get<boolean>('vpnRunning') ?? false;
    const status: string = AppStorage.get<string>('vpnStatus') ?? 'disconnected';
    const active = running || status === 'connecting' || status === 'switching'
      || status === 'disconnecting' || status.startsWith('connected:');
    if (!active) {
      return false;
    }
    await VpnService.disconnect(this.context);
    const deadline = Date.now() + 15000;
    while (Date.now() < deadline) {
      const currentRunning: boolean = AppStorage.get<boolean>('vpnRunning') ?? false;
      const currentStatus: string = AppStorage.get<string>('vpnStatus') ?? '';
      if (!currentRunning && currentStatus === 'disconnected') {
        return true;
      }
      await this.sleep(100);
    }
    throw new Error('backup_vpn_disconnect_timeout');
  }

  private async restoreText(text: string, password: string = ''): Promise<BackupRestoreResult> {
    const stoppedVpn = await this.prepareForRestore();
    const result = await importBackup(this.context, text.trim(), password);
    result.stoppedVpn = stoppedVpn;
    return result;
  }

  private writeTextFileUri(uri: string, content: string): void {
    const file = fs.openSync(uri, fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
    try {
      fs.writeSync(file.fd, content);
    } finally {
      fs.closeSync(file);
    }
  }

  private readTextFileUri(uri: string): string {
    const file = fs.openSync(uri, fs.OpenMode.READ_ONLY);
    try {
      const fileSize = fs.statSync(file.fd).size;
      if (fileSize <= 0) {
        throw new Error('backup_file_empty');
      }
      if (fileSize > 20 * 1024 * 1024) {
        throw new Error('backup_file_too_large');
      }
      const buffer = new ArrayBuffer(fileSize);
      const bytesRead = fs.readSync(file.fd, buffer, { length: fileSize });
      if (bytesRead !== fileSize) {
        throw new Error('backup_file_incomplete');
      }
      const decoder = util.TextDecoder.create('utf-8');
      return decoder.decodeToString(new Uint8Array(buffer, 0, bytesRead));
    } finally {
      fs.closeSync(file);
    }
  }

  /** 导出入口:先问口令(留空 = 旧版明文导出)。 */
  exportBackupFile(): void {
    if (this.backupFileBusy) {
      return;
    }
    this.backupPwdMode = 'export';
    this.backupPassword = '';
    this.backupPwdDialog.open();
  }

  private async onBackupPasswordConfirmed(): Promise<void> {
    if (this.backupPwdMode === 'import') {
      await this.runImportBackup();
      return;
    }
    await this.runExportBackup();
  }

  private async runExportBackup(): Promise<void> {
    if (this.backupFileBusy) {
      return;
    }
    this.backupFileBusy = true;
    try {
      const text = await exportBackup(this.context, this.backupPassword);
      const documentPicker = new picker.DocumentViewPicker(this.context);
      const uris = await documentPicker.save({
        newFileNames: [this.backupFileName()],
        fileSuffixChoices: ['JSON|.json']
      });
      if (uris.length === 0) {
        promptAction.showToast({ message: $r('app.string.backup_export_cancelled') });
        return;
      }
      this.writeTextFileUri(uris[0], text);
      promptAction.showToast({ message: $r('app.string.backup_file_exported') });
    } catch (e) {
      const message = e instanceof Error ? e.message : `${e}`;
      promptAction.showToast({ message: $r('app.string.export_failed', message) });
    } finally {
      this.backupFileBusy = false;
    }
  }

  async importBackupFile(): Promise<void> {
    if (this.backupFileBusy) {
      return;
    }
    this.backupFileBusy = true;
    try {
      const documentPicker = new picker.DocumentViewPicker(this.context);
      const uris = await documentPicker.select({
        maxSelectNumber: 1,
        fileSuffixFilters: ['JSON|.json']
      });
      if (uris.length === 0) {
        promptAction.showToast({ message: $r('app.string.backup_import_cancelled') });
        return;
      }
      const text = this.readTextFileUri(uris[0]).trim();
      if (isEncryptedBackup(text)) {
        this.pendingRestoreText = text;
        this.backupPwdMode = 'import';
        this.backupPassword = '';
        this.backupPwdDialog.open();
        return;
      }
      const result = await this.restoreText(text);
      promptAction.showToast({ message: this.restoreSummary(result) });
    } catch (e) {
      const message = e instanceof Error ? e.message : `${e}`;
      promptAction.showToast({ message: this.backupErrorText(message) });
    } finally {
      this.backupFileBusy = false;
    }
  }

  private async runImportBackup(): Promise<void> {
    const text: string = this.pendingRestoreText;
    this.pendingRestoreText = '';
    if (text.length === 0) {
      return;
    }
    try {
      const result = await this.restoreText(text, this.backupPassword);
      promptAction.showToast({ message: this.restoreSummary(result) });
    } catch (e) {
      const message = e instanceof Error ? e.message : `${e}`;
      promptAction.showToast({ message: this.backupErrorText(message) });
    }
  }

  async runStun(): Promise<void> {
    if (this.stunTesting) {
      return;
    }
    if (this.stunServer.trim().length === 0) {
      promptAction.showToast({ message: $r('app.string.stun_server_required') });
      return;
    }
    this.stunTesting = true;
    this.stunResult = null;
    try {
      this.stunResult = await stunTest(this.stunServer);
    } finally {
      this.stunTesting = false;
    }
  }

  private requestReset(): void {
    AlertDialog.show({
      message: $r('app.string.reset_confirm'),
      primaryButton: { value: $r('app.string.cancel'), action: () => {} },
      secondaryButton: {
        value: $r('app.string.reset_action'),
        fontColor: $r('app.color.error'),
        action: () => {
          AlertDialog.show({
            message: $r('app.string.reset_confirm_final'),
            primaryButton: { value: $r('app.string.cancel'), action: () => {} },
            secondaryButton: {
              value: $r('app.string.reset_action'),
              fontColor: $r('app.color.error'),
              action: () => this.doReset()
            }
          });
        }
      }
    });
  }

  private async doReset(): Promise<void> {
    if (this.resetting) {
      return;
    }
    this.resetting = true;
    try {
      await initStore(this.context);
      await resetAllData();
      LogStore.addLog('[app] 已恢复出厂设置');
      promptAction.showToast({ message: $r('app.string.reset_done') });
    } catch (e) {
      promptAction.showToast({ message: $r('app.string.reset_failed', e instanceof Error ? e.message : `${e}`) });
    } finally {
      this.resetting = false;
    }
  }

  /** W20(§10.5):收集诊断信息 → 预览 → 用户选择复制(不自动上传)。 */
  private async generateDiagnostics(): Promise<void> {
    try {
      const input = new DiagnosticsInput();
      try {
        const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
        input.appVersion = info.versionName;
        input.versionCode = info.versionCode;
      } catch (e) {
        // 版本读取失败:保持「未知」
      }
      input.sdkApiLevel = deviceInfo.sdkApiVersion ?? 0;
      input.kernelVersion = 'sing-box 1.15.0-alpha.13 (OHOS c-shared)';
      input.kernelCapability = RuleSetRepository.describeCapability();
      input.savedRevision = ConfigRepository.getActiveRevision();
      input.runningRevision = AppStorage.get<number>('vpnAppliedRevision') ?? 0;
      input.applyState = `saved=${input.savedRevision} running=${input.runningRevision}`;
      input.errorCategory = '未知';
      try {
        const subs = await listSubs();
        input.subscriptionCount = subs.length;
        const lastFailed = subs.find((x: SubInfo) => x.lastError.length > 0);
        if (lastFailed !== undefined) {
          input.errorCategory = 'subscription';
        }
      } catch (e) {
        // 计数失败保持 0
      }
      try {
        const profiles = await loadProfiles();
        input.profileCount = profiles.length;
      } catch (e) {
        // 同上
      }
      input.probeParams = `url=${this.diagnosticProbeUrl()} timeout/test concurrency 由设置提供`;
      input.probeSummary = '见日志尾部检测记录';
      const lines = LogStore.getLines();
      const tailText = lines.slice(Math.max(0, lines.length - 80)).join(String.fromCharCode(10));
      input.logTail = tailText;
      const text = buildDiagnosticsPackage(input, Date.now());
      const previewText = `${text.substring(0, 400)}${String.fromCharCode(10)}…(共 ${text.length} 字符,已脱敏)`;
      AlertDialog.show({
        title: '诊断包已生成',
        message: previewText,
        autoCancel: true,
        primaryButton: { value: '取消', action: () => {} },
        secondaryButton: {
          value: '复制',
          action: () => {
            void setClipboardText(text);
            promptAction.showToast({ message: '诊断包已复制(脱敏)' });
          }
        }
      });
    } catch (e) {
      promptAction.showToast({ message: `生成诊断包失败: ${e instanceof Error ? e.message : `${e}`}` });
    }
  }

  private diagnosticProbeUrl(): string {
    return 'https://cp.cloudflare.com/generate_204';
  }

  /**
   * 功能入口磁贴(两列):图标 + 标题 + 一行说明。
   * 2026-10-30 用户反馈「一行一个功能显示特别乱」——六个入口原来各占一张整行卡片,
   * 手机上要滚半天;改两列后同一屏就能看全。
   */
  @Builder
  toolTile(symbol: Resource, title: ResourceStr, desc: ResourceStr, url: string, key: string) {
    Column({ space: 5 }) {
      SymbolGlyph(symbol)
        .fontSize(20)
        .fontColor([$r('app.color.primary')])
      Text(title)
        .fontSize(13).fontWeight(700).fontColor($r('app.color.text_1'))
        .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
      Text(desc)
        .fontSize(10.5).fontColor($r('app.color.text_2')).lineHeight(14)
        .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('48.4%')
    .height(92)
    .alignItems(HorizontalAlign.Start)
    .justifyContent(FlexAlign.Center)
    .padding(12)
    .borderRadius(14)
    .backgroundColor($r('app.color.surface'))
    .margin({ bottom: 12 })
    .visualEffect(pressLightEffect(this.litKey === key, true))
    .onTouch((event: TouchEvent) => {
      if (event.type === TouchType.Down) {
        this.litKey = key;
      } else if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
        this.litKey = '';
      }
    })
    .onClick(() => {
      void router.pushUrl({ url: url });
    })
  }

  build() {
    Column() {
      Scroll() {
        Column({ space: 14 }) {
          Column({ space: 10 }) {
            Row() {
              Text('设备状态').fontSize(15).fontWeight(700).fontColor($r('app.color.text_1')).layoutWeight(1)
              Button(this.metricsLoading ? '读取中' : '刷新')
                .height(32).fontSize(12).backgroundColor(Color.Transparent)
                .fontColor($r('app.color.primary')).onClick(() => { void this.refreshDeviceMetrics(); })
            }.width('100%')
            // 直接内联在 build() 中(避免 ArkUI V1 @Builder 按值传 string 导致异步刷新不重绘)
            Row({ space: 8 }) {
              Column({ space: 3 }) {
                Text(this.memoryText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('UI进程内存').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
              Column({ space: 3 }) {
                Text(this.vpnMemoryText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('VPN内核内存').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
              Column({ space: 3 }) {
                Text(this.vpnActiveConnsText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('活跃连接').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
            }.width('100%')
            Row({ space: 8 }) {
              Column({ space: 3 }) {
                Text(this.batteryText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('电池电量').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
              Column({ space: 3 }) {
                Text(this.powerText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('内核CPU').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
              Column({ space: 3 }) {
                Text(this.coreBackendText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('当前内核').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
            }.width('100%')
            Text('UI 内存含 ArkUI/JS 引擎基线；VPN 内核独立运行在 :vpn 进程。系统未开放单应用功耗(mW)，这里显示 :vpn 进程 CPU 占用作为功耗参考。')
              .fontSize(11).fontColor($r('app.color.text_2')).width('100%')
          }.alignItems(HorizontalAlign.Start).width('100%').padding(UiSpec.GAP_MD)
            .borderRadius(UiSpec.CARD_RADIUS).backgroundColor($r('app.color.surface'))

          Column({ space: 10 }) {
            Row() {
              Text('混淆路径流量探测').fontSize(15).fontWeight(700).fontColor($r('app.color.text_1')).layoutWeight(1)
              Button('清零')
                .height(32).fontSize(12).backgroundColor(Color.Transparent)
                .fontColor($r('app.color.text_2')).onClick(() => { void this.clearObfsTraffic(); })
              Button('刷新')
                .height(32).fontSize(12).backgroundColor(Color.Transparent)
                .fontColor($r('app.color.primary')).onClick(() => { this.sendProbeCommand('queryProbeStats'); })
            }.width('100%')
            Row({ space: 8 }) {
              TextInput({ text: this.obfsKeyword, placeholder: '输入混淆关键字，如 dingding' })
                .layoutWeight(1).height(38).fontSize(13)
                .onChange((val: string) => { this.obfsKeyword = val; })
              Button('应用')
                .height(38).fontSize(13).borderRadius(UiSpec.BTN_RADIUS)
                .backgroundColor($r('app.color.primary')).fontColor(Color.White)
                .onClick(() => { void this.applyObfsKeyword(); })
            }.width('100%')
            Row({ space: 8 }) {
              Column({ space: 3 }) {
                Text(this.obfsMatchedText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('走混淆路径').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
              Column({ space: 3 }) {
                Text(this.obfsUnmatchedText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('未走混淆').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
              Column({ space: 3 }) {
                Text(this.obfsDirectText).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
                Text('直连流量').fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)
            }.width('100%')
            Text(`累计明细: 混淆 ${this.obfsMatchedDetail} | 非混淆 ${this.obfsUnmatchedDetail}${this.probeUpdatedText.length > 0 ? ` · ${this.probeUpdatedText}` : ''}`)
              .fontSize(11).fontColor($r('app.color.text_2')).width('100%')
            if (this.obfsSessionDetail.length > 0) {
              Text(this.obfsSessionDetail)
                .fontSize(11).fontColor($r('app.color.text_2')).width('100%')
            }
            if (this.obfsNodeSummary.length > 0) {
              Text(this.obfsNodeSummary)
                .fontSize(11).fontColor($r('app.color.primary')).width('100%')
            }
            Text('跨重连/重启自动累计（按套接字实际收发字节统计，不含 IP/TCP 包头和重传，通常比运营商账单偏低约 3%~10%；无日志）。')
              .fontSize(11).fontColor($r('app.color.text_3')).width('100%')
          }.alignItems(HorizontalAlign.Start).width('100%').padding(UiSpec.GAP_MD)
            .borderRadius(UiSpec.CARD_RADIUS).backgroundColor($r('app.color.surface'))

          Column({ space: 10 }) {
            Text('备份与恢复').fontSize(15).fontWeight(700).fontColor($r('app.color.text_1')).width('100%')
            Text($r('app.string.settings_backup_desc')).fontSize(11.5).fontColor($r('app.color.text_secondary')).width('100%')
            Row({ space: 8 }) {
              Button(this.backupFileBusy ? $r('app.string.processing') : $r('app.string.export_backup_file'))
                .layoutWeight(1).height(UiSpec.BTN_HEIGHT).borderRadius(UiSpec.BTN_RADIUS)
                .backgroundColor($r('app.color.primary')).fontColor(Color.White)
                .onClick(() => this.exportBackupFile())
              Button($r('app.string.restore_from_file')).layoutWeight(1).height(UiSpec.BTN_HEIGHT)
                .borderRadius(UiSpec.BTN_RADIUS).backgroundColor($r('app.color.surface'))
                .fontColor($r('app.color.text_1')).border({ width: 1, color: $r('app.color.btn_outline') })
                .onClick(() => this.importBackupFile())
            }.width('100%')
          }.alignItems(HorizontalAlign.Start).width('100%').padding(UiSpec.GAP_MD)
            .borderRadius(UiSpec.CARD_RADIUS).backgroundColor($r('app.color.surface'))
        }.width('100%').padding({ left: UiSpec.PAGE_PADDING, right: UiSpec.PAGE_PADDING, top: 8, bottom: 20 })
      }.edgeEffect(EdgeEffect.Spring).layoutWeight(1).align(Alignment.Top)
    }.width('100%').height('100%')
  }

  @Builder
  private metricTile(label: string, value: string) {
    Column({ space: 3 }) {
      Text(value).fontSize(16).fontWeight(700).fontColor($r('app.color.primary'))
      Text(label).fontSize(10.5).fontColor($r('app.color.text_2')).maxLines(1)
    }
    .layoutWeight(1)
    .alignItems(HorizontalAlign.Start)
  }
}


/** 备份口令弹窗:导出设口令 / 导入输口令(留空 = 旧版明文导出)。 */
@CustomDialog
struct BackupPasswordDialog {
  @State litKey: string = '';
  controller?: CustomDialogController;
  @Link password: string;
  @Link mode: string;
  onConfirm: () => void = () => {
  };

  build() {
    Column({ space: 10 }) {
      Text(this.mode === 'import' ? $r('app.string.backup_password_title_import')
        : $r('app.string.backup_password_title'))
        .fontSize(16)
        .fontWeight(700)
      Text(this.mode === 'import' ? $r('app.string.backup_password_hint_import')
        : $r('app.string.backup_password_hint'))
        .fontSize(11.5)
        .fontColor($r('app.color.text_secondary'))
        .width('100%')
      TextInput({ text: this.password, placeholder: $r('app.string.backup_password_placeholder') })
        .type(InputType.Password)
        .height(UiSpec.BTN_HEIGHT)
        .onChange((v: string) => {
          this.password = v;
        })
      Row({ space: 8 }) {
        Button($r('app.string.cancel'))
          .backgroundColor($r('app.color.surface'))
          .fontColor($r('app.color.text_primary'))
          .onClick(() => {
            if (this.controller !== undefined) {
              this.controller.close();
            }
          })
        Blank()
        Button($r('app.string.confirm'))
          .backgroundColor(this.litKey === 'pw:ok' ? $r('app.color.primary') : $r('app.color.surface'))
          .fontColor(this.litKey === 'pw:ok' ? $r('app.color.surface') : $r('app.color.text_primary'))
          .onTouch((event: TouchEvent) => {
            if (event.type === TouchType.Down) {
              this.litKey = 'pw:ok';
            } else if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
              this.litKey = '';
            }
          })
          .onClick(() => {
            if (this.controller !== undefined) {
              this.controller.close();
            }
            this.onConfirm();
          })
      }
      .width('100%')
    }
    .padding(16)
    .width('100%')
  }
}
