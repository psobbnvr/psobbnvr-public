#pragma once
// Smooth camera: draws the HUD, the keyboard and the other panels into the
// eyes' pictures, where the headset software would otherwise get each as a
// layer of its own (psobbvr_vr_openxr.cpp says why). One textured rectangle at
// a time, blended over what is there.

#include <cstdint>
#include <cstring>
#include <d3d11.h>

namespace quadpaint {

// Compiled with fxc /O3 /Qstrip_reflect /Qstrip_debug, vs_4_0 and ps_4_0:
//
//   cbuffer Quad : register(b0) { float4 corner[4]; float4 part; };
//   struct Vertex { float4 at : SV_Position; float2 uv : TEXCOORD0; };
//   Vertex vs(uint i : SV_VertexID) {
//       Vertex v;
//       v.at = corner[i];
//       v.uv = part.xy + part.zw * float2(i & 1, i >> 1);
//       return v;
//   }
//   Texture2D image : register(t0);
//   SamplerState filter : register(s0);
//   float4 ps(Vertex v) : SV_Target { return image.Sample(filter, v.uv); }
constexpr uint32_t VERTEX_SHADER[] = {
    0x43425844, 0x19a4b78a, 0xe531aa62, 0xe060057e, 0xfc37575b, 0x00000001, 0x000001b8,
    0x00000003, 0x0000002c, 0x00000060, 0x000000b8, 0x4e475349, 0x0000002c, 0x00000001,
    0x00000008, 0x00000020, 0x00000000, 0x00000006, 0x00000001, 0x00000000, 0x00000101,
    0x565f5653, 0x65747265, 0x00444978, 0x4e47534f, 0x00000050, 0x00000002, 0x00000008,
    0x00000038, 0x00000000, 0x00000001, 0x00000003, 0x00000000, 0x0000000f, 0x00000044,
    0x00000000, 0x00000000, 0x00000003, 0x00000001, 0x00000c03, 0x505f5653, 0x7469736f,
    0x006e6f69, 0x43584554, 0x44524f4f, 0xababab00, 0x52444853, 0x000000f8, 0x00010040,
    0x0000003e, 0x04000859, 0x00208e46, 0x00000000, 0x00000005, 0x04000060, 0x00101012,
    0x00000000, 0x00000006, 0x04000067, 0x001020f2, 0x00000000, 0x00000001, 0x03000065,
    0x00102032, 0x00000001, 0x02000068, 0x00000001, 0x05000036, 0x00100012, 0x00000000,
    0x0010100a, 0x00000000, 0x07000036, 0x001020f2, 0x00000000, 0x04208e46, 0x00000000,
    0x0010000a, 0x00000000, 0x07000001, 0x00100012, 0x00000000, 0x0010100a, 0x00000000,
    0x00004001, 0x00000001, 0x07000055, 0x00100042, 0x00000000, 0x0010100a, 0x00000000,
    0x00004001, 0x00000001, 0x05000056, 0x00100032, 0x00000000, 0x00100086, 0x00000000,
    0x0b000032, 0x00102032, 0x00000001, 0x00208ae6, 0x00000000, 0x00000004, 0x00100046,
    0x00000000, 0x00208046, 0x00000000, 0x00000004, 0x0100003e};
constexpr uint32_t PIXEL_SHADER[] = {
    0x43425844, 0xef1e816c, 0x156cbe82, 0x897fb01c, 0x544d6bca, 0x00000001, 0x00000124,
    0x00000003, 0x0000002c, 0x00000084, 0x000000b8, 0x4e475349, 0x00000050, 0x00000002,
    0x00000008, 0x00000038, 0x00000000, 0x00000001, 0x00000003, 0x00000000, 0x0000000f,
    0x00000044, 0x00000000, 0x00000000, 0x00000003, 0x00000001, 0x00000303, 0x505f5653,
    0x7469736f, 0x006e6f69, 0x43584554, 0x44524f4f, 0xababab00, 0x4e47534f, 0x0000002c,
    0x00000001, 0x00000008, 0x00000020, 0x00000000, 0x00000000, 0x00000003, 0x00000000,
    0x0000000f, 0x545f5653, 0x65677261, 0xabab0074, 0x52444853, 0x00000064, 0x00000040,
    0x00000019, 0x0300005a, 0x00106000, 0x00000000, 0x04001858, 0x00107000, 0x00000000,
    0x00005555, 0x03001062, 0x00101032, 0x00000001, 0x03000065, 0x001020f2, 0x00000000,
    0x09000045, 0x001020f2, 0x00000000, 0x00101046, 0x00000001, 0x00107e46, 0x00000000,
    0x00106000, 0x00000000, 0x0100003e};

enum Blend {
    Opaque,         // as it is
    Premultiplied,  // its colors hold its alpha already
    Over,           // its colors times its alpha, as SteamVR blends a quad
    BLENDS
};

// Used by one thread, or under one lock.
class Painter {
public:
    // False when the card or driver refuses something; not tried again.
    bool Prepare(ID3D11Device* device) {
        if (ready_ || failed_)
            return ready_;
        D3D11_BUFFER_DESC corners = {};
        corners.ByteWidth = sizeof(Quad);
        corners.Usage = D3D11_USAGE_DEFAULT;
        corners.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SAMPLER_DESC filter = {};
        filter.Filter = D3D11_FILTER_ANISOTROPIC;
        filter.MaxAnisotropy = 4;
        filter.AddressU = filter.AddressV = filter.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        filter.ComparisonFunc = D3D11_COMPARISON_NEVER;
        filter.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_BLEND_DESC blend[BLENDS] = {};
        for (int i = 0; i < BLENDS; i++) {
            D3D11_RENDER_TARGET_BLEND_DESC& b = blend[i].RenderTarget[0];
            b.BlendEnable = i != Opaque;
            b.SrcBlend = i == Over ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_ONE;
            b.DestBlend = i == Opaque ? D3D11_BLEND_ZERO : D3D11_BLEND_INV_SRC_ALPHA;
            b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            b.SrcBlendAlpha = D3D11_BLEND_ZERO;
            b.DestBlendAlpha = D3D11_BLEND_ONE;
            b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED |
                                      D3D11_COLOR_WRITE_ENABLE_GREEN |
                                      D3D11_COLOR_WRITE_ENABLE_BLUE;
        }
        D3D11_RASTERIZER_DESC raster = {};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        D3D11_DEPTH_STENCIL_DESC depth = {};
        ready_ =
            SUCCEEDED(device->CreateVertexShader(VERTEX_SHADER, sizeof(VERTEX_SHADER),
                                                 nullptr, &vertex_)) &&
            SUCCEEDED(device->CreatePixelShader(PIXEL_SHADER, sizeof(PIXEL_SHADER), nullptr,
                                                &pixel_)) &&
            SUCCEEDED(device->CreateBuffer(&corners, nullptr, &corners_)) &&
            SUCCEEDED(device->CreateSamplerState(&filter, &filter_)) &&
            SUCCEEDED(device->CreateBlendState(&blend[Opaque], &blend_[Opaque])) &&
            SUCCEEDED(device->CreateBlendState(&blend[Premultiplied],
                                               &blend_[Premultiplied])) &&
            SUCCEEDED(device->CreateBlendState(&blend[Over], &blend_[Over])) &&
            SUCCEEDED(device->CreateRasterizerState(&raster, &raster_)) &&
            SUCCEEDED(device->CreateDepthStencilState(&depth, &depth_));
        if (!ready_) {
            Release();
            failed_ = true;
        }
        return ready_;
    }

    void Begin(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, UINT width,
               UINT height) {
        const D3D11_VIEWPORT port = {0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f};
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->VSSetShader(vertex_, nullptr, 0);
        context->VSSetConstantBuffers(0, 1, &corners_);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(pixel_, nullptr, 0);
        context->PSSetSamplers(0, 1, &filter_);
        context->RSSetState(raster_);
        context->RSSetViewports(1, &port);
        context->OMSetDepthStencilState(depth_, 0);
        context->OMSetRenderTargets(1, &target, nullptr);
    }

    struct Quad {
        // Clip space: top left, top right, bottom left, bottom right.
        float corner[4][4];
        // The part of the image: left, top, width, height, each 0 to 1.
        float part[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    };
    void Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* image,
              const Quad& quad, Blend blend) {
        context->OMSetBlendState(blend_[blend], nullptr, 0xFFFFFFFF);
        context->UpdateSubresource(corners_, 0, nullptr, &quad, 0, 0);
        context->PSSetShaderResources(0, 1, &image);
        context->Draw(4, 0);
    }

    void End(ID3D11DeviceContext* context) {
        ID3D11RenderTargetView* no_target = nullptr;
        ID3D11ShaderResourceView* no_image = nullptr;
        context->OMSetRenderTargets(1, &no_target, nullptr);
        context->PSSetShaderResources(0, 1, &no_image);
    }

    void Release() {
        IUnknown* const all[] = {vertex_,   pixel_,    corners_,  filter_, raster_,
                                 depth_,    blend_[0], blend_[1], blend_[2]};
        for (IUnknown* one : all)
            if (one != nullptr)
                one->Release();
        vertex_ = nullptr;
        pixel_ = nullptr;
        corners_ = nullptr;
        filter_ = nullptr;
        for (ID3D11BlendState*& blend : blend_)
            blend = nullptr;
        raster_ = nullptr;
        depth_ = nullptr;
        ready_ = false;
    }

private:
    bool ready_ = false, failed_ = false;
    ID3D11VertexShader* vertex_ = nullptr;
    ID3D11PixelShader* pixel_ = nullptr;
    ID3D11Buffer* corners_ = nullptr;
    ID3D11SamplerState* filter_ = nullptr;
    ID3D11BlendState* blend_[BLENDS] = {};
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11DepthStencilState* depth_ = nullptr;
};

}  // namespace quadpaint
