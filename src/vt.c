/*
 * Copyright (C) 2010-2011 Robert Ancell.
 * Author: Robert Ancell <robert.ancell@canonical.com>
 *
 * This program is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version. See http://www.gnu.org/copyleft/gpl.html the full text of the
 * license.
 */

#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#ifdef __FreeBSD__
#include <sys/consio.h>
#endif
#ifdef __linux__
#include <linux/vt.h>
#endif
#ifdef __zinnia__
#include <zinnia/console.h>
#endif

#include "vt.h"
#include "configuration.h"

#if defined(__FreeBSD__) || defined(__zinnia__)
#define CONSOLE "/dev/console"
#else
#define CONSOLE "/dev/tty0"
#endif

static GList *used_vts = NULL;

static gint
open_tty (void)
{
    int fd = g_open (CONSOLE, O_RDONLY | O_NOCTTY, 0);
    if (fd < 0)
        g_warning ("Error opening " CONSOLE ": %s", strerror (errno));
    return fd;
}

gboolean
vt_can_multi_seat (void)
{
#if defined(__FreeBSD__) || defined(__zinnia__)
    return TRUE;
#elif defined(__linux__)
    /* Quick check to see if we can multi seat.  This is intentionally the
       same check logind does, just without actually reading from the files.
       Existence will prove whether we have CONFIG_VT built into the kernel. */
    return access ("/dev/tty0", F_OK) == 0 &&
           access ("/sys/class/tty/tty0/active", F_OK) == 0;
#else
    return FALSE;
#endif
}

gint
vt_get_active (void)
{
#if defined(__FreeBSD__) || defined(__zinnia__)
    int active, res;
    int tty_fd = open_tty ();

    if (tty_fd >= 0)
    {
        res = ioctl (tty_fd, VT_GETACTIVE, &active);
        close (tty_fd);
        if (res == 0)
            return active;

        g_warning ("Error using VT_GETACTIVE on " CONSOLE ": %s", strerror (errno));
    }

    return -1;
#elif defined(__linux__)
    /* Pretend always active */
    if (getuid () != 0)
        return 1;

    gint tty_fd = open_tty ();
    gint active = -1;
    if (tty_fd >= 0)
    {
        struct vt_stat vt_state = { 0 };
        if (ioctl (tty_fd, VT_GETSTATE, &vt_state) < 0)
            g_warning ("Error using VT_GETSTATE on /dev/tty0: %s", strerror (errno));
        else
            active = vt_state.v_active;
        close (tty_fd);
    }

    return active;
#else
    return -1;
#endif
}

void
vt_set_active (gint number)
{
#if defined(__FreeBSD__) || defined(__linux__) || defined(__zinnia__)
    g_debug ("Activating VT %d", number);

    /* Pretend always active */
    if (getuid () != 0)
        return;

    gint tty_fd = open_tty ();
    if (tty_fd >= 0)
    {
        int n = number;
        if (ioctl (tty_fd, VT_ACTIVATE, n) < 0)
        {
            g_warning ("Error using VT_ACTIVATE %d on " CONSOLE ": %s", n, strerror (errno));
            close (tty_fd);
            return;
        }

        /* Wait for the VT to become active to avoid a suspected
         * race condition somewhere between LightDM, X, ConsoleKit and the kernel.
         * See https://bugs.launchpad.net/bugs/851612 */
        /* This call sometimes get interrupted (not sure what signal is causing it), so retry if that is the case */
        while (TRUE)
        {
            if (ioctl (tty_fd, VT_WAITACTIVE, n) < 0) 
            {
                if (errno == EINTR)
                    continue;
                g_warning ("Error using VT_WAITACTIVE %d on " CONSOLE ": %s", n, strerror (errno));
            }
            break;
        }

        close (tty_fd);
    }
#endif
}

static gboolean
vt_is_used (gint number)
{
    for (GList *link = used_vts; link; link = link->next)
    {
        int n = GPOINTER_TO_INT (link->data);
        if (n == number)
            return TRUE;
    }

    return FALSE;
}

gint
vt_get_min (void)
{
    gint number = config_get_integer (config_get_instance (), "LightDM", "minimum-vt");
    if (number < 1)
        number = 1;

    return number;
}

gint
vt_get_unused (void)
{
    if (getuid () != 0)
        return -1;

    gint number = vt_get_min ();
    while (vt_is_used (number))
        number++;

    return number;
}

#ifdef __linux__
/* VT number -> file descriptor we hold open on it */
static GHashTable *held_vts = NULL;
#endif

/* Keep reserved VTs open so logind sees them as busy and doesn't start an
 * autovt getty on one before our display server has opened it */
static void
vt_hold (gint number)
{
#ifdef __linux__
    if (getuid () != 0)
        return;

    g_autofree gchar *path = g_strdup_printf ("/dev/tty%d", number);
    int fd = g_open (path, O_RDONLY | O_NOCTTY | O_CLOEXEC, 0);
    if (fd < 0)
    {
        g_warning ("Error opening %s: %s", path, strerror (errno));
        return;
    }

    if (!held_vts)
        held_vts = g_hash_table_new (g_direct_hash, g_direct_equal);
    g_hash_table_insert (held_vts, GINT_TO_POINTER (number), GINT_TO_POINTER (fd));
#endif
}

static void
vt_release (gint number)
{
#ifdef __linux__
    gpointer fd;
    if (held_vts && g_hash_table_lookup_extended (held_vts, GINT_TO_POINTER (number), NULL, &fd))
    {
        close (GPOINTER_TO_INT (fd));
        g_hash_table_remove (held_vts, GINT_TO_POINTER (number));
    }
#endif
}

void
vt_ref (gint number)
{
    g_debug ("Using VT %d", number);
    if (!vt_is_used (number))
        vt_hold (number);
    used_vts = g_list_append (used_vts, GINT_TO_POINTER (number));
}

void
vt_unref (gint number)
{
    g_debug ("Releasing VT %d", number);
    used_vts = g_list_remove (used_vts, GINT_TO_POINTER (number));
    if (!vt_is_used (number))
        vt_release (number);
}
