#ifndef KODIWEB_WIN_PIPE_H
#define KODIWEB_WIN_PIPE_H

#include <windows.h>
#include <stdbool.h>
#include <string.h>

#include "cefhost_protocol.h"

static inline bool ch_win_read(HANDLE pipe, void* data, DWORD size)
{
  char* bytes = (char*)data;
  while (size)
  {
    DWORD count;
    if (!ReadFile(pipe, bytes, size, &count, NULL) || !count)
      return false;
    size -= count;
    bytes += count;
  }
  return true;
}

static inline int ch_win_recv(HANDLE pipe, char* packet)
{
  struct ch_msg_header h;
  if (!ch_win_read(pipe, &h, sizeof h) || h.len > CH_MAX_MSG - sizeof h ||
      !ch_win_read(pipe, packet + sizeof h, h.len))
    return -1;
  memcpy(packet, &h, sizeof h);
  return (int)(sizeof h + h.len);
}

/* One write keeps the header and body together. Callers serialize writers. */
static inline bool ch_win_send(HANDLE pipe, int window, uint32_t type, const void* data, uint32_t len)
{
  char packet[CH_MAX_MSG];
  const DWORD extra = window ? sizeof(struct ch_window) : 0;
  if (len > sizeof packet - sizeof(struct ch_msg_header) - extra)
    return false;
  struct ch_msg_header h = {window ? CH_WINDOW : type, len + extra};
  memcpy(packet, &h, sizeof h);
  if (window)
  {
    const struct ch_window target = {window, type};
    memcpy(packet + sizeof h, &target, extra);
  }
  if (len)
    memcpy(packet + sizeof h + extra, data, len);
  DWORD count;
  const DWORD total = sizeof h + extra + len;
  return WriteFile(pipe, packet, total, &count, NULL) && count == total;
}

#endif
