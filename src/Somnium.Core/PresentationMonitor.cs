namespace Somnium.Core;

// The SDK's active flag is a configuration acknowledgement. The game can
// still be presenting elsewhere, so require progress on the actual counters.
public sealed class PresentationMonitor
{
    private ulong _real, _generated;
    private bool _sampled, _wasEnabled;
    private float _lastOutput, _lastGeneration;
    public bool Presenting { get; private set; }
    public bool Generating { get; private set; }
    public bool Stalled { get; private set; }

    public void Observe(float now, bool focused, in SomniumRuntimeStatus status)
    {
        bool active = ((SomniumStatusFlags)status.StatusFlags & SomniumStatusFlags.FsrFrameGenActive) != 0;
        if (!focused || !_sampled || status.RealPresentCount < _real ||
            status.InterpolatedPresentCount < _generated)
        {
            Presenting = Generating = Stalled = false;
            _lastOutput = _lastGeneration = now;
        }
        else
        {
            if (status.RealPresentCount > _real)
            {
                _lastOutput = now;
                Presenting = true;
            }
            if (now - _lastOutput >= .75f) Presenting = false;

            if (!active || !_wasEnabled)
            {
                Generating = false;
                _lastGeneration = now;
            }
            if (active && status.InterpolatedPresentCount > _generated)
            {
                Generating = true;
                _lastGeneration = now;
            }
            Stalled = active && now - _lastGeneration >= .75f;
            if (Stalled || !Presenting) Generating = false;
        }
        _sampled = focused;
        _wasEnabled = active;
        _real = status.RealPresentCount;
        _generated = status.InterpolatedPresentCount;
    }
}
