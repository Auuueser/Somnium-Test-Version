namespace Somnium.Core;

/// <summary>Tracks the game's latest FPS or VSync choice without changing its saved settings.</summary>
public sealed class GameFrameRateOverride
{
    private (int Target, int VSync)? _restore;

    public (int Target, int VSync) Resolve(bool unlock, int target, int vSync)
    {
        var current = (target, vSync);
        // The game sets both values together, including when settings change mid-session.
        if (current != (-1, 0))
            _restore = current;

        if (unlock)
            return (-1, 0);

        var result = _restore ?? current;
        _restore = null;
        return result;
    }
}
