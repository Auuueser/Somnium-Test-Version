namespace Somnium.Core;

// A new output texture must receive a successful render event before the HUD can use it.
// Failure is session-local. Changing unrelated settings must not restart a failed renderer.
public sealed class RenderGuard
{
    private ulong _firstFrame;
    private ulong _lastSubmitted;
    private int _unconfirmed;
    private int _misses;
    public string? Failure { get; private set; }
    public bool CanPresent => Failure == null && _firstFrame != 0 && _lastSubmitted >= _firstFrame;

    public void BeginOutput(ulong firstFrame)
    {
        _firstFrame = firstFrame;
    }

    public void QueuedUpscale()
    {
        // A full 16-slot submission ring can hold eight two-pass frames.
        if (++_unconfirmed >= 8) Fail("No response from render thread");
    }

    public void Observe(int error, ulong submitted)
    {
        if (error != 0)
            Fail($"Native rendering error {error}");
        if (submitted > _lastSubmitted)
        {
            _lastSubmitted = submitted;
            _unconfirmed = 0;
        }
    }

    public void Fail(string reason) => Failure ??= reason;
    public void Presented() => _misses = 0;

    // HDRP may temporarily omit camera inputs while switching scenes.
    public void Miss(string reason)
    {
        if (++_misses >= 3) Fail(reason);
    }

    public void Apply(SomniumSettings snapshot)
    {
        if (Failure != null) snapshot.Enabled = false;
    }
}
