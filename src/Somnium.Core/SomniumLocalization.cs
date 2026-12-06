namespace Somnium.Core;

public static class SomniumLocalization
{
    public static string Pick(bool useChinese, string zh, string en) => useChinese ? zh : en;

    public static string FsrProviderDescription(bool useChinese) => Pick(
        useChinese,
        "FSR 超分辨率后端：Fsr3=默认 FSR 3.1.6（兼容全部 DX12 显卡）；Fsr4Experimental=实验性 FSR 4.1.2 ML（需 AMD RDNA 3/4 与 SDK 2.4.0+，不支持时自动回退至 FSR 3.1.6）。",
        "FSR upscaler provider: Fsr3 = default FSR 3.1.6 (all DX12 GPUs); Fsr4Experimental = experimental FSR 4.1.2 ML (requires RDNA 3/4 and SDK 2.4.0+; automatically falls back to FSR 3.1.6 if unsupported).");

    public static string WorldTextFilteringDescription(bool useChinese) => Pick(
        useChinese,
        "世界空间字体抗闪烁：将 TextMeshPro 字体图集升级为三线性过滤与 16x 各向异性过滤，显著减轻飞船屏幕与设施标牌文字的远景闪烁。",
        "World-space text anti-shimmer: upgrades loaded TextMeshPro font atlases to Trilinear + 16x Anisotropic Filtering to reduce shimmer on ship monitors and signage.");

    public static string ModDescription(bool useChinese) => Pick(
        useChinese,
        "为《致命公司》引入 AMD FSR 3.1.6（含实验性 FSR 4.1.2 ML）超分辨率、FSR 3 帧生成（HUD-Less 防重影）与 AMD Anti-Lag 2 低延迟技术。",
        "Brings AMD FSR 3.1.6 (with experimental FSR 4.1.2 ML) Super Resolution, FSR 3 Frame Generation (HUD-Less), and AMD Anti-Lag 2 low-latency tech to Lethal Company.");
}
