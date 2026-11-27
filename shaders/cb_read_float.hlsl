cbuffer InputCb : register(b0)
{
    float4 gValue0;
};

RWByteAddressBuffer gOut : register(u0);

[numthreads(1, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x == 0)
        gOut.Store(0, asuint(gValue0.x));
}
