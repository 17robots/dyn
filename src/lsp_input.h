#ifndef DYN_LSP_INPUT_H
#define DYN_LSP_INPUT_H
#ifndef _WIN32
#include <poll.h>
#endif

/* One bounded framing buffer. Nonblocking lookahead never waits for the rest of
   a partial header/body; ordinary reads block only when no work is pending. */
typedef struct {
  char *data;
  size_t length, capacity;
  bool eof, failed;
} LspInput;
static char *lsp_input_next(LspInput *input, bool wait) {
  const size_t limit = 16u * 1024u * 1024u, header_limit = 8192;
  for (;;) {
    size_t header_end = 0, body_length = 0;
    if (input->length) {
      size_t scan = input->length < header_limit ? input->length : header_limit;
      for (size_t i = 0; i < scan; ++i) {
        if (i + 3 < scan && input->data[i] == '\r' &&
            input->data[i + 1] == '\n' && input->data[i + 2] == '\r' &&
            input->data[i + 3] == '\n') {
          header_end = i + 4;
          break;
        }
        if (i + 1 < scan && input->data[i] == '\n' &&
            input->data[i + 1] == '\n') {
          header_end = i + 2;
          break;
        }
      }
      if (header_end) {
        if (memchr(input->data, 0, header_end)) {
          input->failed = true;
          return NULL;
        }
        const char *line = input->data, *stop = input->data + header_end;
        bool found = false;
        while (line < stop) {
          if ((size_t)(stop - line) >= 15 &&
              !strncasecmp(line, "Content-Length:", 15)) {
            const char *number = line + 15;
            while (number < stop && (*number == ' ' || *number == '\t'))
              ++number;
            char *tail;
            errno = 0;
            unsigned long long value = strtoull(number, &tail, 10);
            const char *after = tail;
            while (after < stop && (*after == ' ' || *after == '\t'))
              ++after;
            if (found || number >= stop || !isdigit((unsigned char)*number) ||
                tail == number || errno || !value || value > limit ||
                after >= stop || (*after != '\r' && *after != '\n') ||
                (*after == '\r' && (after + 1 >= stop || after[1] != '\n'))) {
              input->failed = true;
              return NULL;
            }
            body_length = (size_t)value;
            found = true;
          }
          const char *next = memchr(line, '\n', (size_t)(stop - line));
          if (!next) break;
          line = next + 1;
        }
        if (!found || header_end > header_limit) { input->failed = true; return NULL; }
        if (input->length >= header_end + body_length) {
          char *body = malloc(body_length + 1);
          if (!body) { input->failed = true; return NULL; }
          memcpy(body, input->data + header_end, body_length);
          body[body_length] = 0;
          /* Embedded NUL is invalid JSON, retain a syntactically invalid body. */
          if (memchr(body, 0, body_length)) body[0] = 0;
          input->length -= header_end + body_length;
          memmove(input->data, input->data + header_end + body_length, input->length);
          input->data[input->length] = 0;
          return body;
        }
      } else if (input->length >= header_limit) {
        input->failed = true; return NULL;
      }
    }
    if (input->eof || input->failed) {
      if (input->length) input->failed = true;
      return NULL;
    }
#ifdef _WIN32
    if (!wait) {
      DWORD available = 0;
      HANDLE handle = (HANDLE)_get_osfhandle(STDIN_FILENO);
      if (handle == INVALID_HANDLE_VALUE ||
          GetFileType(handle) != FILE_TYPE_PIPE)
        return NULL;
      if (!PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL)) {
        input->eof = true;
        continue;
      }
      if (!available) return NULL;
    }
#else
    struct pollfd fd = {.fd = STDIN_FILENO, .events = POLLIN};
    int ready;
    do ready = poll(&fd, 1, wait ? -1 : 0); while (ready < 0 && errno == EINTR);
    if (!ready) return NULL;
    if (ready < 0 || (fd.revents & (POLLERR | POLLNVAL))) { input->failed = true; return NULL; }
#endif
    if (input->capacity - input->length < 4097) {
      size_t capacity = input->capacity ? input->capacity * 2 : 8192;
      if (capacity > limit + header_limit + 4096) capacity = limit + header_limit + 4096;
      if (capacity <= input->length + 1) { input->failed = true; return NULL; }
      char *data = realloc(input->data, capacity);
      if (!data) { input->failed = true; return NULL; }
      input->data = data; input->capacity = capacity;
    }
    ssize_t got = read(STDIN_FILENO, input->data + input->length,
                       input->capacity - input->length - 1);
    if (got < 0) { if (errno == EINTR) continue; input->failed = true; return NULL; }
    if (!got) input->eof = true;
    else input->length += (size_t)got;
    input->data[input->length] = 0;
  }
}
#endif
