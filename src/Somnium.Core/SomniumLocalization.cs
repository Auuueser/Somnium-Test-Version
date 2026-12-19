namespace Somnium.Core;

public static class SomniumLocalization
{
    public static string Pick(bool useChinese, string zh, string en) => useChinese ? zh : en;

    public static string FsrProviderDescription(bool useChinese) => Pick(
        useChinese,
        "默认使用 FSR 3.1.6。选择实验性 FSR 4.1.2 后，若当前显卡或驱动不支持，将尝试自动切换至 FSR 3。",
        "Use FSR 3.1.6 by default. Experimental FSR 4.1.2 will try FSR 3 if the GPU or driver does not support it.");

    public static string WorldTextFilteringDescription(bool useChinese) => Pick(
        useChinese,
        "世界空间字体抗闪烁：将 TextMeshPro 字体图集升级为三线性过滤与 16x 各向异性过滤，显著减轻飞船屏幕与设施标牌文字的远景闪烁。",
        "World-space text anti-shimmer: upgrades loaded TextMeshPro font atlases to Trilinear + 16x Anisotropic Filtering to reduce shimmer on ship monitors and signage.");

    public static string ModDescription(bool useChinese) => Pick(
        useChinese,
        "为《致命公司》提供 FSR 3/4 超分辨率、帧生成和 AMD Anti-Lag 2 低延迟。",
        "Lethal Company with FSR 3/4 upscaling, frame generation and AMD Anti-Lag 2 for lower latency.");
}
