import bundleManager from '@ohos.bundle.bundleManager';
import { UiSpec } from '../common/UiSpec';
import { CoreManager } from '../core/CoreManager';

const NATIVE_CORE_VERSION = 'native-cpp 1.0.0 (lwIP + mbedTLS + picoquic)';
const CORE_VERSION = 'sing-box 1.15.0-alpha.13 (OHOS c-shared)';

/**
 * 关于页。只显示本地版本、内核版本和许可证信息。
 */
@Component
export struct AboutPage {
  @State appVersion: string = '';
  @State coreVersion: string = NATIVE_CORE_VERSION;
  onOpenDrawer: () => void = () => {};

  aboutToAppear(): void {
    try {
      const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
      this.appVersion = info.versionName;
    } catch (e) {
      this.appVersion = '';
    }
    try {
      const backend = CoreManager.getCoreBackend();
      this.coreVersion = backend === 'sing-box' ? CORE_VERSION : NATIVE_CORE_VERSION;
    } catch (e) {
      this.coreVersion = NATIVE_CORE_VERSION;
    }
  }

  build() {
    Column() {
      /* 标题与抽屉入口都在壳层的 HDS 顶栏里(Index.shellTitleBar),这里不再自带页头 */

      Scroll() {
        Column({ space: 14 }) {
          Column({ space: 10 }) {
            Image($r('app.media.icon')).width(72).height(72).borderRadius(18)
            Text($r('app.string.brand_name'))
              .fontSize(20).fontWeight(800).fontColor($r('app.color.text_1')).width('100%')
            this.InfoRow($r('app.string.settings_about_version'), this.appVersion.length > 0 ? this.appVersion : '—')
            this.InfoRow($r('app.string.about_core_version'), this.coreVersion)
          }
          .alignItems(HorizontalAlign.Start)
          .width('100%')
          .padding(UiSpec.GAP_MD)
          .borderRadius(UiSpec.CARD_RADIUS)
          .backgroundColor($r('app.color.surface'))

          Column({ space: 6 }) {
            Text($r('app.string.about_license_title'))
              .fontSize(13).fontWeight(700).fontColor($r('app.color.text_2')).width('100%')
            Text($r('app.string.about_license_body'))
              .fontSize(11.5).fontColor($r('app.color.text_secondary')).width('100%')
          }
          .alignItems(HorizontalAlign.Start)
          .width('100%')
          .padding(UiSpec.GAP_MD)
          .borderRadius(UiSpec.CARD_RADIUS)
          .backgroundColor($r('app.color.surface'))
        }
        .width('100%')
        .padding({ left: UiSpec.PAGE_PADDING, right: UiSpec.PAGE_PADDING, top: 8, bottom: 20 })
      }
        .edgeEffect(EdgeEffect.Spring)
      .layoutWeight(1)
      .align(Alignment.Top)
    }
    .width('100%')
    .height('100%')
  }

  @Builder
  InfoRow(label: ResourceStr, value: string) {
    Row() {
      Text(label).fontSize(12.5).fontColor($r('app.color.text_2')).layoutWeight(1)
      Text(value)
        .fontSize(12.5).fontWeight(600).fontColor($r('app.color.text_1'))
        .fontFamily('monospace')
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }.width('100%')
  }
}
