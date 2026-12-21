#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <vector>

#include "water_detail.h"
#include "water_shader.h"

namespace water {

using Microsoft::WRL::ComPtr;
static std::vector<uint8_t> bytecode;

// Called once by the installer, before any draws can enter this code.
// Neither the default path nor the independent swim option needs a compiler.
static bool compileShader() {
    if (!bytecode.empty()) return true;
    HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return false;
    const auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile"));
    if (compile) {
        ComPtr<ID3DBlob> data;
        if (SUCCEEDED(compile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "main", "ps_4_1",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &data, nullptr))) {
            auto* code = static_cast<const uint8_t*>(data->GetBufferPointer());
            bytecode.assign(code, code + data->GetBufferSize());
        }
    }
    FreeLibrary(dll);
    return !bytecode.empty();
}

// Let the stock shader own the two device children. This follows device
// recreation without retaining an old device in the proxy or in a TLS slot.
static bool resources(ID3D11PixelShader* stock, ComPtr<ID3D11PixelShader>& shader,
                      ComPtr<ID3D11Buffer>& buffer) {
    constexpr GUID shaderId{0xa0c12987, 0x690e, 0x418e, {0x99,0x76,0x66,0x4a,0x4c,0x37,0x09,0xb5}};
    constexpr GUID bufferId{0x3561dca1, 0x0f9b, 0x43bc, {0xbf,0x22,0x29,0x5a,0xe1,0x19,0x4a,0x74}};
    UINT n = sizeof(void*);
    stock->GetPrivateData(shaderId, &n, shader.GetAddressOf());
    n = sizeof(void*);
    stock->GetPrivateData(bufferId, &n, buffer.GetAddressOf());
    if (shader && buffer) return true;
    ComPtr<ID3D11Device> device;
    stock->GetDevice(&device);
    if (!shader && (FAILED(device->CreatePixelShader(bytecode.data(), bytecode.size(), nullptr, &shader)) ||
                    FAILED(stock->SetPrivateDataInterface(shaderId, shader.Get())))) return false;
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(Constants);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (!buffer && (FAILED(device->CreateBuffer(&desc, nullptr, &buffer)) ||
                    FAILED(stock->SetPrivateDataInterface(bufferId, buffer.Get())))) return false;
    return true;
}

// Check both StagePS's cache and the D3D11 context bindings on immediate and
// deferred contexts so foreign shader or b10 overrides are neither drawn over
// nor clobbered when restoring state.
template <class Draw>
static bool submit(ID3D11DeviceContext* ctx, ID3D11PixelShader* expected, const Constants& data,
                   Draw draw) {
    ComPtr<ID3D11PixelShader> stock, shader;
    if (!ctx || !expected) return false;
    ctx->PSGetShader(&stock, nullptr, nullptr);
    if (stock.Get() != expected) return false;
    ComPtr<ID3D11Buffer> prevCb, cb;
    ctx->PSGetConstantBuffers(10, 1, &prevCb);
    if (prevCb) return false;
    if (!resources(stock.Get(), shader, cb)) return false;
    ctx->UpdateSubresource(cb.Get(), 0, nullptr, &data, 0, 0);
    ctx->PSSetConstantBuffers(10, 1, cb.GetAddressOf());
    ctx->PSSetShader(shader.Get(), nullptr, 0);
    draw();
    ctx->PSSetShader(stock.Get(), nullptr, 0);
    ID3D11Buffer* restore = prevCb.Get();
    ctx->PSSetConstantBuffers(10, 1, &restore);
    return true;
}

}  // namespace water
