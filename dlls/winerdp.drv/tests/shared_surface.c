/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 */

/* Standalone POSIX IPC regression test. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "shared_surface.h"

int main(void)
{
    struct rdp_ipc ipc;
    struct rdp_shared_surface writer, reader;
    struct rdp_surface_message msg;
    struct rdp_shared_header old = {0}, next = {0};
    struct rdp_rect damage;
    int fd, status, ret, i;
    pid_t child;

    old.initialized = next.initialized = 1;
    old.serial = 10;
    next.serial = 11;
    next.damage = (struct rdp_rect){1, 2, 4, 6};
    assert(rdp_shared_damage(&old, &next, 8, 8, &damage));
    assert(!memcmp(&damage, &next.damage, sizeof(damage)));
    next.serial++;
    assert(!rdp_shared_damage(&old, &next, 8, 8, &damage));
    next.serial--;
    next.damage.right = 9;
    assert(!rdp_shared_damage(&old, &next, 8, 8, &damage));

    assert(rdp_ipc_start(&ipc));
    assert(rdp_ipc_valid_path(ipc.path));
    assert(!rdp_ipc_valid_path("/tmp/not-a-wine-rdp-socket"));
    assert(!rdp_ipc_receive(&ipc, &msg, &fd));
    child = fork();
    assert(child >= 0);
    if (!child)
    {
        rdp_shared_init(&writer);
        assert(rdp_shared_create(&writer, ipc.path, 0x10020, 0x1234, 1, 8, 8));
        assert(rdp_shared_lock(&writer, 1));
        rdp_fb_clear(&writer.fb, 1, 2, 3);
        writer.header->visible = 1;
        writer.header->initialized = 1;
        writer.header->rect.right = 8;
        writer.header->rect.bottom = 8;
        writer.header->serial = 1;
        writer.header->damage = writer.fb.damage;
        rdp_shared_unlock(&writer);
        assert(rdp_ipc_send(ipc.path, &writer.message, writer.reader_fd));
        rdp_shared_close(&writer);
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    for (i = 0; i < 100; ++i)
    {
        ret = rdp_ipc_receive(&ipc, &msg, &fd);
        if (ret) break;
        usleep(1000);
    }
    assert(ret == 1 && msg.hwnd == 0x10020 && msg.pid == 0x1234);
    rdp_shared_init(&reader);
    assert(rdp_shared_open(&reader, &msg, fd));
    assert(rdp_shared_lock(&reader, 0));
    assert(reader.header->serial == 1 && reader.header->visible && reader.header->initialized);
    assert(reader.header->damage.right == 8 && reader.header->damage.bottom == 8);
    assert(reader.fb.pixels[0] == 1 && reader.fb.pixels[1] == 2 &&
           reader.fb.pixels[2] == 3 && reader.fb.pixels[3] == 255);
    rdp_shared_unlock(&reader);
    rdp_shared_close(&reader);

    /* In-process producer/owner must also use independent lock descriptions. */
    rdp_shared_init(&writer);
    assert(rdp_shared_create(&writer, ipc.path, 1, 1, 2, 2, 2));
    assert(rdp_ipc_send(ipc.path, &writer.message, writer.reader_fd));
    assert(rdp_ipc_receive(&ipc, &msg, &fd) == 1);
    rdp_shared_init(&reader);
    assert(rdp_shared_open(&reader, &msg, fd));
    assert(rdp_shared_lock(&writer, 1));
    assert(!rdp_shared_lock(&reader, 0));
    rdp_shared_unlock(&writer);
    assert(rdp_shared_lock(&reader, 0));
    rdp_shared_unlock(&reader);
    rdp_shared_close(&reader);

    msg = writer.message;
    msg.version++;
    assert(rdp_ipc_send(ipc.path, &msg, writer.reader_fd));
    assert(rdp_ipc_receive(&ipc, &msg, &fd) == -1 && fd == -1);
    msg = writer.message;
    msg.width = 8192;
    msg.height = 8192;
    assert(rdp_ipc_send(ipc.path, &msg, writer.reader_fd));
    assert(rdp_ipc_receive(&ipc, &msg, &fd) == 1);
    rdp_shared_init(&reader);
    assert(!rdp_shared_open(&reader, &msg, fd));
    rdp_shared_close(&writer);
    rdp_ipc_stop(&ipc);
    puts("RDP shared surface tests passed");
    return 0;
}
