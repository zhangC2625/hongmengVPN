import common from '@ohos.app.ability.common';
import promptAction from '@ohos.promptAction';
import { UiSpec } from '../common/UiSpec';
import ConfigurationConstant from '@ohos.app.ability.ConfigurationConstant';
import { AppSettings } from '../model/Profile';
import { initStore, loadSettings, saveSettings, LogStore } from '../model/Store';
import { geoReady, downloadGeoAssets, importGeoAssetFromFile, geoAssetInfos, downloadGeoAsset, deleteGeoAsset, GeoAssetInfo } from '../utils/GeoAssets';
import { formatBytes } from '../utils/TrafficStats';
import { pressLightEffect } from '../common/Effects';
import { publishAccent } from '../common/Theme';
import window from '@ohos.window';
/* P4/W16-A:设置 Schema + 待应用差异模型(纯模型,无 I/O;§12.1/§12.2/§12.4) */
import {
  APPLY_IMMEDIATE, APPLY_NEXT_TASK, APPLY_RECONNECT, SettingDef, SettingsDiff, SettingsDiffItem,
  settingDefs, settingDefOf, sectionDefs, SectionDef,
  diffSettings, ImpactPart, impactParts, searchSettings, sectionDefaults, defaultsForAll
} from '../model/SettingsSchema';
import { ConfigRepository } from '../core/ConfigRepository';
import { ApplyCoordinator, ApplyState } from '../core/ApplyCoordinator';
import { SnapshotContent } from '../model/ConfigSnapshot';
import { VpnCommand, publishVpnCommand } from '../core/VpnIpc';

/** SettingDef.labelToken → 本地化文案(54 项 = SettingsSchema registry 全量,§24.2-6/§12.1;
 *  tests/i18n-keys.cjs 断言映射与 registry 逐键对齐,加设置字段漏登记这里会红)。Map 用 $r 静态登记,不能动态拼键。 */
const SETTING_LABELS: Map<string, ResourceStr> = new Map<string, ResourceStr>([
  ['settings_mode', $r('app.string.settings_mode')],
  ['settings_direct_domains', $r('app.string.settings_direct_domains')],
  ['settings_direct_ip', $r('app.string.settings_direct_ip')],
  ['settings_resolve_destination', $r('app.string.settings_resolve_destination')],
  ['settings_sniff_mode', $r('app.string.settings_sniff_mode')],
  ['settings_bypass_lan', $r('app.string.settings_bypass_lan')],
  ['settings_remote_dns', $r('app.string.settings_remote_dns')],
  ['settings_direct_dns', $r('app.string.settings_direct_dns')],
  ['settings_remote_dns_strategy', $r('app.string.settings_remote_dns_strategy')],
  ['settings_direct_dns_strategy', $r('app.string.settings_direct_dns_strategy')],
  ['settings_server_dns_strategy', $r('app.string.settings_server_dns_strategy')],
  ['settings_dns_routing', $r('app.string.settings_dns_routing')],
  ['settings_fake_dns', $r('app.string.settings_fake_dns')],
  ['settings_ipv6', $r('app.string.settings_ipv6')],
  ['settings_ipv6_mode', $r('app.string.settings_ipv6_mode')],
  ['settings_mixed_port', $r('app.string.settings_mixed_port')],
  ['settings_allow_access', $r('app.string.settings_allow_access')],
  ['settings_per_app_mode', $r('app.string.settings_per_app_mode')],
  ['settings_per_app_list', $r('app.string.settings_per_app_list')],
  ['settings_per_app_entries', $r('app.string.settings_per_app_entries')],
  ['settings_test_url', $r('app.string.settings_test_url')],
  ['settings_test_concurrent', $r('app.string.settings_test_concurrent')],
  ['settings_latency_test_mode', $r('app.string.settings_latency_test_mode')],
  ['settings_test_timeout', $r('app.string.settings_test_timeout')],
  ['settings_test_retries', $r('app.string.settings_test_retries')],
  ['settings_test_samples', $r('app.string.settings_test_samples')],
  ['settings_test_expect_status', $r('app.string.settings_test_expect_status')],
  ['settings_test_bypass_tunnel', $r('app.string.settings_test_bypass_tunnel')],
  ['settings_latency_stale', $r('app.string.settings_latency_stale')],
  ['settings_auto_update_subs', $r('app.string.settings_auto_update_subs')],
  ['settings_sub_update_interval', $r('app.string.settings_sub_update_interval')],
  ['settings_appearance', $r('app.string.settings_appearance')],
  ['settings_haptic', $r('app.string.settings_haptic')],
  ['settings_liquid_glass', $r('app.string.settings_liquid_glass')],
  ['settings_always_show_address', $r('app.string.settings_always_show_address')],
  ['settings_notification_group', $r('app.string.settings_notification_group')],
  ['settings_notification_profile', $r('app.string.settings_notification_profile')],
  ['settings_nav_layout', $r('app.string.settings_nav_layout')],
  ['settings_profile_sort', $r('app.string.settings_profile_sort')],
  ['settings_speed_interval', $r('app.string.settings_speed_interval')],
  ['settings_schedule_vpn', $r('app.string.settings_schedule_vpn')],
  ['settings_schedule_start', $r('app.string.settings_schedule_start')],
  ['settings_schedule_stop', $r('app.string.settings_schedule_stop')],
  ['settings_schedule_days', $r('app.string.settings_schedule_days')],
  ['settings_network_reset', $r('app.string.settings_network_reset')],
  ['settings_profile_traffic', $r('app.string.settings_profile_traffic')],
  ['settings_mtu', $r('app.string.settings_mtu')],
  ['settings_stack', $r('app.string.settings_stack')],
  ['settings_log_level', $r('app.string.settings_log_level')],
  ['settings_allow_insecure', $r('app.string.settings_allow_insecure')],
  ['settings_sub_allow_insecure', $r('app.string.settings_sub_allow_insecure')],
  ['settings_clash_api', $r('app.string.settings_clash_api')],
  ['settings_clash_port', $r('app.string.settings_clash_port')],
  ['settings_clash_secret', $r('app.string.settings_clash_secret')],
  ['settings_global_custom', $r('app.string.settings_global_custom')],
  ['settings_coexist_fix', $r('app.string.settings_coexist_fix')],
  ['settings_lan_auth_user', $r('app.string.settings_lan_auth_user')],
  ['settings_lan_auth_pass', $r('app.string.settings_lan_auth_pass')],
  ['settings_theme_accent', $r('app.string.settings_theme_accent')],
  ['settings_home_sections', $r('app.string.settings_home_sections')],
  ['settings_log_enabled', $r('app.string.settings_log_enabled')]
]);

/** SectionDef.labelToken → 本地化(9 分区;与 SETTING_LABELS 同口径,tests/i18n-keys.cjs 守键存在) */
const SECTION_LABELS: Map<string, ResourceStr> = new Map<string, ResourceStr>([
  ['settings_section_appearance', $r('app.string.settings_section_appearance')],
  ['settings_section_startup', $r('app.string.settings_section_startup')],
  ['settings_section_probe', $r('app.string.settings_section_probe')],
  ['settings_section_dns', $r('app.string.settings_section_dns')],
  ['settings_section_ipv6', $r('app.string.settings_section_ipv6')],
  ['settings_section_inbound', $r('app.string.settings_section_inbound')],
  ['settings_section_mode', $r('app.string.settings_section_mode')],
  ['settings_section_perapp', $r('app.string.settings_section_perapp')],
  ['settings_section_advanced', $r('app.string.settings_section_advanced')]
]);

@Component
export struct SettingsPage {
  @State s: AppSettings = new AppSettings();
  @State loading: boolean = true;
  @State failed: boolean = false;
  @State saving: boolean = false;
  onSettingsChanged: (settings: AppSettings) => void = (_s: AppSettings) => {};
  onDetails: (tab: number) => void = (_tab: number) => {};
  onApplyDraft: () => void = () => {};
  private context: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
  private lastSaved: string = '';

  aboutToAppear(): void {
    void this.load();
  }

  private async load(): Promise<void> {
    this.loading = true;
    try {
      await initStore(this.context);
      this.s = await loadSettings();
      this.lastSaved = JSON.stringify(this.s);
      this.failed = false;
    } catch (e) {
      this.failed = true;
    } finally {
      this.loading = false;
    }
  }

  private async persist(): Promise<void> {
    const next = JSON.stringify(this.s);
    if (this.saving || this.lastSaved === next) { return; }
    const prev = JSON.parse(this.lastSaved) as AppSettings;
    const snapshot = JSON.parse(next) as AppSettings;
    this.saving = true;
    try {
      await saveSettings(snapshot);
      this.lastSaved = next;
      this.onSettingsChanged(snapshot);
      if (prev.logEnabled !== snapshot.logEnabled || prev.logLevel !== snapshot.logLevel) {
        this.onApplyDraft();
      }
      if (prev.appearance !== snapshot.appearance) {
        this.context.setColorMode(snapshot.appearance === 'dark' ? ConfigurationConstant.ColorMode.COLOR_MODE_DARK :
          (snapshot.appearance === 'light' ? ConfigurationConstant.ColorMode.COLOR_MODE_LIGHT :
            ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET));
      }
    } catch (e) {
      this.s = JSON.parse(this.lastSaved) as AppSettings;
      promptAction.showToast({ message: $r('app.string.save_failed_reason', String(e)) });
    } finally {
      this.saving = false;
      if (this.lastSaved !== JSON.stringify(this.s)) { void this.persist(); }
    }
  }

  private chooseTime(start: boolean): void {
    const time = (start ? this.s.scheduleStartTime : this.s.scheduleStopTime).split(':');
    const selected = new Date();
    selected.setHours(Number(time[0]), Number(time[1]), 0, 0);
    this.getUIContext().showTimePickerDialog({
      selected: selected, useMilitaryTime: true,
      onAccept: (value: TimePickerResult) => {
        const result = String(value.hour).padStart(2, '0') + ':' + String(value.minute).padStart(2, '0');
        if (result === (start ? this.s.scheduleStopTime : this.s.scheduleStartTime)) {
          promptAction.showToast({ message: '开始和结束时间不能相同' });
          return;
        }
        if (start) { this.s.scheduleStartTime = result; } else { this.s.scheduleStopTime = result; }
        void this.persist();
      }
    });
  }

  private includesDay(day: number): boolean {
    return this.s.scheduleWeekdays.split(',').includes(String(day));
  }

  private chooseDay(day: number): void {
    const days = [1, 2, 3, 4, 5, 6, 7].filter((d: number) => d === day ? !this.includesDay(d) : this.includesDay(d));
    if (days.length === 0) {
      promptAction.showToast({ message: '请至少保留一天' });
      return;
    }
    this.s.scheduleWeekdays = days.join(',');
    void this.persist();
  }

  @Builder
  private caption(label: string) {
    Text(label).width('100%').fontSize(13).fontColor($r('app.color.text_2'))
      .padding({ left: 14, top: 15, bottom: 7 })
  }

  @Builder
  private line() {
    Divider().strokeWidth(UiSpec.HAIRLINE_WIDTH).color($r('app.color.hairline'))
  }

  @Builder
  private switchRow(title: ResourceStr, on: boolean, update: (value: boolean) => void) {
    Row({ space: 10 }) {
      Text(title).fontSize(16).fontColor($r('app.color.text_1')).layoutWeight(1)
      Toggle({ type: ToggleType.Switch, isOn: on }).selectedColor($r('app.color.toggle_on'))
        .onChange((v: boolean) => {
          if (v !== on) { update(v); void this.persist(); }
        })
    }.width('100%').constraintSize({ minHeight: 52 })
  }

  @Builder
  private link(title: ResourceStr, detail: string, action: () => void) {
    Row({ space: 8 }) {
      Text(title).fontSize(16).fontColor($r('app.color.text_1')).layoutWeight(1)
      Text(detail).fontSize(15).fontColor($r('app.color.primary'))
      SymbolGlyph($r('sys.symbol.chevron_left')).fontSize(14)
        .fontColor([$r('app.color.text_3')]).rotate({ angle: 180 })
    }.width('100%').constraintSize({ minHeight: 50 }).onClick(action)
  }

  @Builder
  private choices(labels: Array<string>, values: Array<string>, current: () => string, pick: (v: string) => void) {
    Row({ space: 3 }) {
      ForEach(values, (v: string, i: number) => {
        Button(labels[i], { type: ButtonType.Normal }).layoutWeight(1).height(36)
          .fontSize(14).padding(0).borderRadius(9).fontColor($r('app.color.text_1'))
          .backgroundColor(current() === v ? $r('app.color.surface') : Color.Transparent)
          .accessibilitySelected(current() === v)
          .onClick(() => { pick(v); void this.persist(); })
      }, (v: string) => v)
    }.padding(3).borderRadius(12).backgroundColor($r('app.color.segment_bg')).width('100%')
  }

  build() {
    Column() {
      if (this.loading) {
        LoadingProgress().width(28).height(28).color($r('app.color.primary'))
      } else if (this.failed) {
        Button($r('app.string.reload')).onClick(() => { void this.load(); })
      } else {
        Scroll() {
          Column() {
            this.caption('连接')
            Column() {
              this.switchRow($r('app.string.settings_strict_all_obfs'), this.s.strictAllObfs, (v: boolean) => {
                this.s.strictAllObfs = v;
              })
              this.line()
              this.switchRow($r('app.string.settings_schedule_vpn'), this.s.scheduleVpnEnabled, (v: boolean) => {
                this.s.scheduleVpnEnabled = v;
              })
              if (this.s.scheduleVpnEnabled) {
                this.line()
                this.link($r('app.string.settings_schedule_start'), this.s.scheduleStartTime, () => this.chooseTime(true))
                this.line()
                this.link($r('app.string.settings_schedule_stop'),
                  (this.s.scheduleStopTime < this.s.scheduleStartTime ? '次日 ' : '') + this.s.scheduleStopTime,
                  () => this.chooseTime(false))
                this.line()
                Row({ space: 3 }) {
                  ForEach(['一', '二', '三', '四', '五', '六', '日'], (name: string, i: number) => {
                    Button(name, { type: ButtonType.Normal }).layoutWeight(1).height(40).borderRadius(12)
                      .fontSize(14).padding(0).accessibilityText('星期' + name)
                      .accessibilitySelected(this.includesDay(i + 1))
                      .fontColor(this.includesDay(i + 1) ? Color.White : $r('app.color.text_2'))
                      .backgroundColor(this.includesDay(i + 1) ? $r('app.color.accent_fill') : $r('app.color.segment_bg'))
                      .onClick(() => this.chooseDay(i + 1))
                  }, (name: string) => name)
                }.width('100%').padding({ top: 12, bottom: 12 })
              }
            }.width('100%').padding({ left: 16, right: 16 }).backgroundColor($r('app.color.surface')).borderRadius(16)
            Text($r('app.string.settings_strict_all_obfs_desc')).width('100%').fontSize(13)
              .padding({ top: 8, left: 12, right: 12 }).fontColor($r('app.color.text_2'))
            if (this.s.scheduleVpnEnabled) {
              Text($r('app.string.settings_schedule_vpn_desc')).width('100%').fontSize(13)
                .padding({ top: 4, left: 12, right: 12 }).fontColor($r('app.color.text_2'))
            }
            this.caption('外观')
            Column() {
              this.choices(['跟随系统', '浅色', '深色'], ['system', 'light', 'dark'],
                () => this.s.appearance, (v: string) => { this.s.appearance = v; })
              this.switchRow($r('app.string.settings_always_show_address'), this.s.alwaysShowAddress,
                (v: boolean) => { this.s.alwaysShowAddress = v; })
            }.width('100%').padding({ left: 16, right: 16, top: 14 }).backgroundColor($r('app.color.surface')).borderRadius(16)
            this.caption('手动测速')
            Column() {
              this.choices(['URL Test', 'TCPing'], ['url', 'tcp'], () => this.s.latencyTestMode,
                (v: string) => { this.s.latencyTestMode = v; })
              Text(this.s.latencyTestMode === 'tcp' ? '仅测试节点端口的握手延迟。' : '通过节点请求测试网址，检查连接是否可用。')
                .width('100%').fontSize(13).fontColor($r('app.color.text_2')).margin({ top: 10 })
            }.width('100%').padding(14).backgroundColor($r('app.color.surface')).borderRadius(16)
            this.caption('其他')
            Column() {
              this.switchRow($r('app.string.settings_log_enabled'), this.s.logEnabled,
                (v: boolean) => { this.s.logEnabled = v; })
              if (this.s.logEnabled) {
                this.line()
                this.link($r('app.string.logs'), '', () => { this.onDetails(4); })
              }
              this.line()
              this.link($r('app.string.nav_about'), 'ylsVPN', () => { this.onDetails(6); })
            }.width('100%').padding({ left: 16, right: 16 }).backgroundColor($r('app.color.surface')).borderRadius(16)
            Text('设置自动保存。更改日志开关可能使 VPN 重新连接。')
              .width('100%').fontSize(13).fontColor($r('app.color.text_2')).padding(12)
          }.width('100%').padding({ left: 16, right: 16, bottom: 18 }).enabled(!this.saving)
        }.layoutWeight(1).align(Alignment.Top)
      }
    }.width('100%').height('100%')
  }
}
