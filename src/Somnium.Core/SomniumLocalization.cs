namespace Somnium.Core;

public static class SomniumLocalization
{
    public static string Pick(bool useChinese, string zh, string en) => useChinese ? zh : en;
}
