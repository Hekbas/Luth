// Non-finite scrub: a NaN or Inf value becomes black. A poisoned texel otherwise sticks in a temporal history and
// spreads through every filter that reads it. Applied per texel, before any filtering, so a scrubbed NaN gives
// exactly the image a black texel would (the harness finite-scrub gate).
public float3 Finite(float3 c)
{
    return all(c == c) && all(abs(c) < 1.0e30) ? c : float3(0.0);
}
