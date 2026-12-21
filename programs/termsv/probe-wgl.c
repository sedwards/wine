/*
 * Headless RDP WGL and Direct3D 9 presentation smoke test.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#define COBJMACROS
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <GL/gl.h>
#include <d3d9.h>

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void pump(void)
{
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

/* Keep each stage visible long enough for an RDP client to inspect it. */
static int probe_wgl(HWND hwnd)
{
    PIXELFORMATDESCRIPTOR pfd = {0};
    HDC dc = GetDC(hwnd);
    HGLRC ctx = NULL;
    int count, format, i, ok = 0;
    GLubyte pixel[4];
    const char *renderer, *vendor, *version;

    if (!dc) return 0;
    count = DescribePixelFormat(dc, 0, 0, NULL);
    printf("WGL: %d pixel formats\n", count);
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;
    if (!(format = ChoosePixelFormat(dc, &pfd)))
    {
        fprintf(stderr, "ChoosePixelFormat failed: %lu\n", GetLastError());
        goto done;
    }
    if (!DescribePixelFormat(dc, format, sizeof(pfd), &pfd))
    {
        fprintf(stderr, "DescribePixelFormat failed: %lu\n", GetLastError());
        goto done;
    }
    printf("WGL: format %d flags %#lx color %u depth %u stencil %u\n",
           format, pfd.dwFlags, pfd.cColorBits, pfd.cDepthBits, pfd.cStencilBits);
    if ((pfd.dwFlags & (PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER)) !=
        (PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER)) goto done;
    if (!SetPixelFormat(dc, format, &pfd) || !(ctx = wglCreateContext(dc)) ||
        !wglMakeCurrent(dc, ctx))
    {
        fprintf(stderr, "WGL context initialization failed: %lu\n", GetLastError());
        goto done;
    }
    renderer = (const char *)glGetString(GL_RENDERER);
    vendor = (const char *)glGetString(GL_VENDOR);
    version = (const char *)glGetString(GL_VERSION);
    printf("WGL renderer: %s; vendor: %s; version: %s\n",
           renderer ? renderer : "(null)", vendor ? vendor : "(null)", version ? version : "(null)");
    fflush(stdout);
    glDrawBuffer(GL_BACK);
    glReadBuffer(GL_BACK);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    if (glGetError() || pixel[0] < 240 || pixel[1] > 15 || pixel[2] > 15)
    {
        fprintf(stderr, "WGL backbuffer pixel check failed\n");
        goto done;
    }
    for (i = 0; i < 150; ++i)
    {
        glClearColor((i / 50) == 0, (i / 50) == 1, (i / 50) == 2, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (!SwapBuffers(dc))
        {
            fprintf(stderr, "SwapBuffers failed: %lu\n", GetLastError());
            goto done;
        }
        pump();
        Sleep(10);
    }
    ok = 1;
done:
    if (ctx)
    {
        wglMakeCurrent(NULL, NULL);
        wglDeleteContext(ctx);
    }
    ReleaseDC(hwnd, dc);
    return ok;
}

static int probe_d3d9(HWND hwnd)
{
    IDirect3D9 *d3d;
    IDirect3DDevice9 *device = NULL;
    D3DPRESENT_PARAMETERS params = {0};
    D3DADAPTER_IDENTIFIER9 ident;
    HRESULT hr;
    int i, ok = 0;

    if (!(d3d = Direct3DCreate9(D3D_SDK_VERSION)))
    {
        fprintf(stderr, "Direct3DCreate9 failed\n");
        return 0;
    }
    hr = IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &ident);
    if (SUCCEEDED(hr))
        printf("D3D9 adapter: %s (vendor %#lx, device %#lx)\n",
               ident.Description, ident.VendorId, ident.DeviceId);
    params.Windowed = TRUE;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.hDeviceWindow = hwnd;
    params.BackBufferFormat = D3DFMT_UNKNOWN;
    params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                 D3DCREATE_SOFTWARE_VERTEXPROCESSING, &params, &device);
    if (FAILED(hr))
    {
        fprintf(stderr, "D3D9 CreateDevice failed: %#lx\n", (unsigned long)hr);
        goto done;
    }
    for (i = 0; i < 150; ++i)
    {
        D3DCOLOR color = D3DCOLOR_XRGB((i / 50) == 0 ? 255 : 0,
                                       (i / 50) == 1 ? 255 : 0,
                                       (i / 50) == 2 ? 255 : 0);
        hr = IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET, color, 1.0f, 0);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL);
        if (FAILED(hr))
        {
            fprintf(stderr, "D3D9 Clear/Present failed: %#lx\n", (unsigned long)hr);
            goto done;
        }
        pump();
        Sleep(10);
    }
    ok = 1;
done:
    if (device) IDirect3DDevice9_Release(device);
    IDirect3D9_Release(d3d);
    return ok;
}

int main(int argc, char **argv)
{
    WNDCLASSW cls = {0};
    HWND hwnd;
    int wgl = argc < 2 || !strcmp(argv[1], "wgl");
    int d3d = argc < 2 || !strcmp(argv[1], "d3d9");
    int ret = 0;

    if (!wgl && !d3d)
    {
        fprintf(stderr, "usage: probe-wgl [wgl|d3d9]\n");
        return 2;
    }
    cls.style = CS_OWNDC;
    cls.lpfnWndProc = wndproc;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpszClassName = L"WineRdpProbe";
    if (!RegisterClassW(&cls)) return 2;
    if (wgl)
    {
        hwnd = CreateWindowW(cls.lpszClassName, L"RDP WGL probe (red, green, blue)",
                             WS_OVERLAPPEDWINDOW | WS_VISIBLE, 32, 32, 640, 480,
                             NULL, NULL, cls.hInstance, NULL);
        if (!hwnd) return 2;
        if (!probe_wgl(hwnd)) ret |= 1;
        DestroyWindow(hwnd);
    }
    if (d3d)
    {
        hwnd = CreateWindowW(cls.lpszClassName, L"RDP Direct3D 9 probe (red, green, blue)",
                             WS_OVERLAPPEDWINDOW | WS_VISIBLE, 32, 32, 640, 480,
                             NULL, NULL, cls.hInstance, NULL);
        if (!hwnd) return 2;
        if (!probe_d3d9(hwnd)) ret |= 2;
        DestroyWindow(hwnd);
    }
    printf("Smoke test exit status: %d (visible client presentation must be checked separately)\n", ret);
    return ret;
}
