#ifndef KODI_PIPE_IO_WIN_H_
#define KODI_PIPE_IO_WIN_H_

#include <windows.h>

namespace kodi_pipe {

// Complete or drain every operation before the caller releases its buffer.
inline bool Transfer(HANDLE pipe, bool write, void* buffer, DWORD size,
                     HANDLE event, HANDLE stop, DWORD timeout, DWORD& bytes,
                     bool* timed_out = nullptr) {
  if (stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0)
    return false;
  OVERLAPPED operation{};
  operation.hEvent = event;
  ResetEvent(event);
  const BOOL done = write ? WriteFile(pipe, buffer, size, nullptr, &operation)
                          : ReadFile(pipe, buffer, size, nullptr, &operation);
  if (!done) {
    if (GetLastError() != ERROR_IO_PENDING)
      return false;
    const HANDLE events[] = {event, stop};
    const DWORD wait = WaitForMultipleObjects(stop ? 2 : 1, events, FALSE, timeout);
    if (wait != WAIT_OBJECT_0) {
      CancelIoEx(pipe, &operation);
      // Completion can win the race with cancellation; do not discard bytes
      // that have already been removed from the pipe.
      if (GetOverlappedResult(pipe, &operation, &bytes, TRUE))
        return bytes > 0;
      if (timed_out)
        *timed_out = wait == WAIT_TIMEOUT && GetLastError() == ERROR_OPERATION_ABORTED;
      return false;
    }
  }
  return GetOverlappedResult(pipe, &operation, &bytes, FALSE) && bytes > 0;
}

}  // namespace kodi_pipe

#endif  // KODI_PIPE_IO_WIN_H_
