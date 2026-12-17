/*
 * Support functions for Wine dll registrations
 *
 * Copyright (c) 2010 Alexandre Julliard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * In addition to the permissions in the GNU Lesser General Public License,
 * the authors give you unlimited permission to link the compiled version
 * of this file with other programs, and to distribute those programs
 * without any restriction coming from the use of this file.  (The GNU
 * Lesser General Public License restrictions do apply in other respects;
 * for example, they cover modification of the file, and distribution when
 * not linked into another program.)
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>

#define COBJMACROS
#define ATL_INITGUID
#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "ole2.h"
#include "rpcproxy.h"
#include "atliface.h"

static inline void *image_base(void)
{
#ifdef __WINE_PE_BUILD
    extern IMAGE_DOS_HEADER __ImageBase;
    return (void *)&__ImageBase;
#else
    extern IMAGE_NT_HEADERS __wine_spec_nt_header;
    return (void *)((__wine_spec_nt_header.OptionalHeader.ImageBase + 0xffff) & ~0xffff);
#endif
}

static const WCHAR atl100W[] = {'a','t','l','1','0','0','.','d','l','l',0};
static const WCHAR regtypeW[] = {'W','I','N','E','_','R','E','G','I','S','T','R','Y',0};
static const WCHAR moduleW[] = {'M','O','D','U','L','E',0};
static const WCHAR systemrootW[] = {'S','y','s','t','e','m','R','o','o','t',0};

struct reg_info
{
    IRegistrar  *registrar;
    BOOL         do_register;
    HRESULT      result;
};

static HMODULE atl100;
static HRESULT (WINAPI *pAtlCreateRegistrar)(IRegistrar**);

static IRegistrar *create_registrar( HMODULE inst, struct reg_info *info )
{
    if (!pAtlCreateRegistrar)
    {
        if (!(atl100 = LoadLibraryW( atl100W )) ||
            !(pAtlCreateRegistrar = (void *)GetProcAddress( atl100, "AtlCreateRegistrar" )))
        {
            info->result = E_NOINTERFACE;
            return NULL;
        }
    }

    info->result = pAtlCreateRegistrar( &info->registrar );
    if (SUCCEEDED( info->result ))
    {
        WCHAR str[MAX_PATH];

        DWORD len = GetModuleFileNameW( inst, str, MAX_PATH );
        if (!len || len >= MAX_PATH) info->result = E_FAIL;
        else info->result = IRegistrar_AddReplacement( info->registrar, moduleW, str );
        if (SUCCEEDED(info->result))
        {
            len = GetEnvironmentVariableW( systemrootW, str, MAX_PATH );
            if (!len || len >= MAX_PATH) info->result = E_FAIL;
            else info->result = IRegistrar_AddReplacement( info->registrar, systemrootW, str );
        }
    }
    return SUCCEEDED(info->result) ? info->registrar : NULL;
}

static BOOL CALLBACK register_resource( HMODULE module, LPCWSTR type, LPWSTR name, LONG_PTR arg )
{
    struct reg_info *info = (struct reg_info *)arg;
    WCHAR *buffer;
    HRSRC rsrc = FindResourceW( module, name, type );
    char *str = LoadResource( module, rsrc );
    DWORD lenW, lenA = SizeofResource( module, rsrc );

    if (!str || !lenA)
    {
        info->result = HRESULT_FROM_WIN32( ERROR_RESOURCE_DATA_NOT_FOUND );
        return FALSE;
    }
    if (!info->registrar && !create_registrar( module, info )) return FALSE;
    lenW = MultiByteToWideChar( CP_UTF8, 0, str, lenA, NULL, 0 );
    if (!lenW)
    {
        info->result = HRESULT_FROM_WIN32( GetLastError() );
        return FALSE;
    }
    if (!(buffer = HeapAlloc( GetProcessHeap(), 0, (lenW + 1) * sizeof(WCHAR) )))
    {
        info->result = E_OUTOFMEMORY;
        return FALSE;
    }
    if (!MultiByteToWideChar( CP_UTF8, 0, str, lenA, buffer, lenW ))
    {
        info->result = HRESULT_FROM_WIN32( GetLastError() );
        HeapFree( GetProcessHeap(), 0, buffer );
        return FALSE;
    }
    buffer[lenW] = 0;

    if (info->do_register)
        info->result = IRegistrar_StringRegister( info->registrar, buffer );
    else
        info->result = IRegistrar_StringUnregister( info->registrar, buffer );

    HeapFree( GetProcessHeap(), 0, buffer );
    return SUCCEEDED(info->result);
}

HRESULT __cdecl __wine_register_resources(void)
{
    struct reg_info info;

    info.registrar = NULL;
    info.do_register = TRUE;
    info.result = S_OK;
    if (!EnumResourceNamesW( image_base(), regtypeW, register_resource, (LONG_PTR)&info ) &&
        SUCCEEDED(info.result))
    {
        DWORD error = GetLastError();
        /* Modules with no registration resources are permitted. */
        if (error != ERROR_RESOURCE_TYPE_NOT_FOUND)
            info.result = HRESULT_FROM_WIN32( error ? error : ERROR_RESOURCE_DATA_NOT_FOUND );
    }
    if (info.registrar) IRegistrar_Release( info.registrar );
    return info.result;
}

HRESULT __cdecl __wine_unregister_resources(void)
{
    struct reg_info info;

    info.registrar = NULL;
    info.do_register = FALSE;
    info.result = S_OK;
    if (!EnumResourceNamesW( image_base(), regtypeW, register_resource, (LONG_PTR)&info ) &&
        SUCCEEDED(info.result))
    {
        DWORD error = GetLastError();
        /* Modules with no registration resources are permitted. */
        if (error != ERROR_RESOURCE_TYPE_NOT_FOUND)
            info.result = HRESULT_FROM_WIN32( error ? error : ERROR_RESOURCE_DATA_NOT_FOUND );
    }
    if (info.registrar) IRegistrar_Release( info.registrar );
    return info.result;
}
