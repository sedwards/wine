/*
 * Headless RDP Direct3D 11 shader and swapchain presentation probe.
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>
#include <string.h>

#define WIDTH 1280
#define HEIGHT 720
#define TARGET_FPS 60
#define DURATION_SECONDS 10

static const char shader_source[] =
    "struct V { float4 pos : SV_Position; float3 color : COLOR0; };\n"
    "V vs(uint id : SV_VertexID) {\n"
    "    V o;\n"
    "    float2 p = id == 0 ? float2(0,0.7) : id == 1 ? float2(0.7,-0.7) : float2(-0.7,-0.7);\n"
    "    o.pos = float4(p,0,1);\n"
    "    o.color = float3(id == 0 ? 1.0 : 0.0, id == 1 ? 1.0 : 0.0, id == 2 ? 1.0 : 0.0);\n"
    "    return o;\n"
    "}\n"
    "float4 ps(V i) : SV_Target { return float4(i.color,1); }\n";

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_DESTROY)
    {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int pump(void)
{
    MSG msg;

    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) return 0;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 1;
}

static HRESULT compile_shader(const char *entry, const char *target, ID3DBlob **code)
{
    ID3DBlob *errors = NULL;
    HRESULT hr;

    hr = D3DCompile(shader_source, sizeof(shader_source) - 1, "rdp-probe", NULL, NULL,
                    entry, target, 0, 0, code, &errors);
    if (errors)
    {
        fwrite(ID3D10Blob_GetBufferPointer(errors), 1, ID3D10Blob_GetBufferSize(errors), stderr);
        ID3D10Blob_Release(errors);
    }
    return hr;
}

static void report_adapter(ID3D11Device *device)
{
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIAdapter1 *adapter1 = NULL;
    DXGI_ADAPTER_DESC1 desc;

    if (SUCCEEDED(ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi)) &&
        SUCCEEDED(IDXGIDevice_GetAdapter(dxgi, &adapter)) &&
        SUCCEEDED(IDXGIAdapter_QueryInterface(adapter, &IID_IDXGIAdapter1, (void **)&adapter1)) &&
        SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter1, &desc)))
        printf("D3D11 adapter: %ls; vendor %#x device %#x flags %#x (software flag %s)\n",
               desc.Description, desc.VendorId, desc.DeviceId, desc.Flags,
               desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ? "set" : "clear");
    else
        puts("Unable to query DXGI adapter identity");
    if (adapter1) IDXGIAdapter1_Release(adapter1);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi) IDXGIDevice_Release(dxgi);
}

int main(int argc, char **argv)
{
    WNDCLASSW cls = {0};
    RECT rect = {0, 0, WIDTH, HEIGHT};
    DXGI_SWAP_CHAIN_DESC desc = {0};
    D3D11_VIEWPORT viewport = {0, 0, WIDTH, HEIGHT, 0, 1};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    IDXGISwapChain *chain = NULL;
    ID3D11Texture2D *back = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3DBlob *vs_code = NULL, *ps_code = NULL;
    D3D_FEATURE_LEVEL level;
    LARGE_INTEGER freq, start, now, before, after;
    LONGLONG deadline, period, present_ticks = 0, max_ticks = 0;
    unsigned int frames = 0, occluded = 0;
    int result = 1, rgba = argc == 2 && !strcmp(argv[1], "rgba");
    HRESULT hr = E_FAIL;
    const char *stage = "window creation";
    HWND hwnd;

    if (argc > 2 || (argc == 2 && !rgba && strcmp(argv[1], "bgra")))
    {
        fprintf(stderr, "Usage: probe-d3d11 [bgra|rgba]\n");
        return 2;
    }
    cls.lpfnWndProc = wndproc;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpszClassName = L"WineRdpD3D11Probe";
    if (!RegisterClassW(&cls) || !AdjustWindowRect(&rect, style, FALSE)) return 1;
    hwnd = CreateWindowW(cls.lpszClassName, L"Wine RDP D3D11 shader probe", style,
                         0, 0, rect.right - rect.left, rect.bottom - rect.top,
                         NULL, NULL, cls.hInstance, NULL);
    if (!hwnd) return 1;

    desc.BufferDesc.Width = WIDTH;
    desc.BufferDesc.Height = HEIGHT;
    desc.BufferDesc.Format = rgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.OutputWindow = hwnd;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    stage = "D3D11CreateDeviceAndSwapChain";
    printf("D3D11 requested swapchain format: %s8\n", rgba ? "RGBA" : "BGRA");
    hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                       D3D11_SDK_VERSION, &desc, &chain, &device, &level, &context);
    if (FAILED(hr)) goto done;
    printf("D3D11 feature level: %#x\n", (unsigned int)level);
    report_adapter(device);
    fflush(stdout);

    stage = "GetBuffer";
    if (FAILED(hr = IDXGISwapChain_GetBuffer(chain, 0, &IID_ID3D11Texture2D, (void **)&back))) goto done;
    stage = "CreateRenderTargetView";
    if (FAILED(hr = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)back, NULL, &rtv))) goto done;
    stage = "compile vertex shader";
    if (FAILED(hr = compile_shader("vs", "vs_4_0", &vs_code))) goto done;
    stage = "compile pixel shader";
    if (FAILED(hr = compile_shader("ps", "ps_4_0", &ps_code))) goto done;
    stage = "CreateVertexShader";
    hr = ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs_code),
                                        ID3D10Blob_GetBufferSize(vs_code), NULL, &vs);
    if (FAILED(hr)) goto done;
    stage = "CreatePixelShader";
    hr = ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps_code),
                                       ID3D10Blob_GetBufferSize(ps_code), NULL, &ps);
    if (FAILED(hr)) goto done;

    ID3D11DeviceContext_OMSetRenderTargets(context, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(context, 1, &viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(context, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(context, ps, NULL, 0);

    stage = "performance counter";
    hr = E_FAIL;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart < TARGET_FPS ||
        !QueryPerformanceCounter(&start)) goto done;
    period = freq.QuadPart / TARGET_FPS;
    deadline = start.QuadPart;
    now = start;
    while (pump())
    {
        float phase, color[4];

        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart >= DURATION_SECONDS * freq.QuadPart) break;
        if (now.QuadPart < deadline)
        {
            Sleep(1);
            continue;
        }
        phase = (float)(frames % 120) / 119.0f;
        color[0] = 0.05f + 0.4f * phase;
        color[1] = 0.05f;
        color[2] = 0.45f - 0.4f * phase;
        color[3] = 1.0f;
        ID3D11DeviceContext_ClearRenderTargetView(context, rtv, color);
        ID3D11DeviceContext_Draw(context, 3, 0);
        QueryPerformanceCounter(&before);
        stage = "Present";
        hr = IDXGISwapChain_Present(chain, 0, 0);
        QueryPerformanceCounter(&after);
        if (FAILED(hr)) goto done;
        if (hr == DXGI_STATUS_OCCLUDED) ++occluded;
        ++frames;
        present_ticks += after.QuadPart - before.QuadPart;
        if (after.QuadPart - before.QuadPart > max_ticks) max_ticks = after.QuadPart - before.QuadPart;
        /* Do not submit a burst of old frames after a stall. */
        deadline += period;
        if (deadline < after.QuadPart) deadline = after.QuadPart;
    }
    QueryPerformanceCounter(&now);
    if (frames && now.QuadPart > start.QuadPart)
    {
        printf("Present calls: %u (occluded %u), %.2f calls/s, mean CPU Present %.3f ms, max %.3f ms\n",
               frames, occluded, frames * (double)freq.QuadPart / (now.QuadPart - start.QuadPart),
               1000.0 * present_ticks / freq.QuadPart / frames, 1000.0 * max_ticks / freq.QuadPart);
    }
    if (frames > occluded) result = 0;
    else { stage = "no visible presentation reported"; hr = E_FAIL; }

done:
    if (result)
    {
        fprintf(stderr, "D3D11 probe failed at %s: %#lx\n", stage, (unsigned long)hr);
        if (device) fprintf(stderr, "Device removed reason: %#lx\n",
                            (unsigned long)ID3D11Device_GetDeviceRemovedReason(device));
    }
    if (context) ID3D11DeviceContext_ClearState(context);
    if (ps) ID3D11PixelShader_Release(ps);
    if (vs) ID3D11VertexShader_Release(vs);
    if (ps_code) ID3D10Blob_Release(ps_code);
    if (vs_code) ID3D10Blob_Release(vs_code);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (back) ID3D11Texture2D_Release(back);
    if (chain) IDXGISwapChain_Release(chain);
    if (context) ID3D11DeviceContext_Release(context);
    if (device) ID3D11Device_Release(device);
    if (IsWindow(hwnd)) DestroyWindow(hwnd);
    puts("Verify the triangle and changing background on the RDP client; API success is not proof of GPU or client presentation.");
    return result;
}
