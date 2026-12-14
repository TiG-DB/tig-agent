/* HTTP requests through curl, shared by the TiG Notary and hub clients. Each request keeps its files in a directory
   that only the agent can read, so a signed request or a token never goes on a command line. */
#include "agent.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

int agent_http_files_open(agent_http_files *files, const char *directory) {
  int descriptor;

  if (snprintf(files->base, sizeof(files->base), "%s/request-XXXXXX", directory) >= (int)sizeof(files->base)) {
    return -1;
  }
  descriptor = mkstemp(files->base);
  if (descriptor < 0) {
    agent_log_error("%s: %s", files->base, strerror(errno));
    return -1;
  }
  close(descriptor);
  snprintf(files->signature, sizeof(files->signature), "%s.sig", files->base);
  snprintf(files->body, sizeof(files->body), "%s.body", files->base);
  snprintf(files->headers, sizeof(files->headers), "%s.headers", files->base);
  snprintf(files->reply, sizeof(files->reply), "%s.reply", files->base);
  snprintf(files->auth, sizeof(files->auth), "%s.auth", files->base);
  return 0;
}

void agent_http_files_remove(const agent_http_files *files) {
  unlink(files->base);
  unlink(files->signature);
  unlink(files->body);
  unlink(files->headers);
  unlink(files->reply);
  unlink(files->auth);
}

int agent_write_file(const char *path, const char *first, const char *second) {
  FILE *file = fopen(path, "wb");
  size_t first_length = strlen(first);
  size_t second_length = second != 0 ? strlen(second) : 0;
  int failed;

  if (file == 0) {
    agent_log_error("%s: %s", path, strerror(errno));
    return -1;
  }
  failed = fwrite(first, 1, first_length, file) != first_length ||
           (second_length > 0 && fwrite(second, 1, second_length, file) != second_length);
  if (fclose(file) != 0 || failed) {
    agent_log_error("%s: %s", path, strerror(errno));
    return -1;
  }
  return 0;
}

static void agent_trim_end(char *text) {
  size_t length = strlen(text);

  while (length > 0 && isspace((unsigned char)text[length - 1])) {
    text[--length] = '\0';
  }
}

void agent_http_header(const char *path, const char *name, char *value, size_t value_size) {
  char line[512];
  FILE *file = fopen(path, "r");
  size_t length = strlen(name);

  value[0] = '\0';
  if (file == 0) {
    return;
  }
  while (fgets(line, sizeof(line), file) != 0) {
    if (strncasecmp(line, name, length) == 0) {
      char *text = line + length;

      while (*text == ' ' || *text == '\t') {
        ++text;
      }
      agent_trim_end(text);
      snprintf(value, value_size, "%s", text);
    }
  }
  fclose(file);
}

int agent_sign_request(const char *key_path, const char *namespace_name, const agent_http_files *files,
                       const char *request) {
  char signature[2048];
  char output[1024];
  const char *argv[] = {"ssh-keygen", "-q", "-Y", "sign", "-n", namespace_name, "-f", key_path, files->base, 0};

  if (agent_write_file(files->base, request, 0) != 0) {
    return -1;
  }
  unlink(files->signature);
  if (agent_run(argv, 0, output, sizeof(output), 30) != 0) {
    agent_log_error("ssh-keygen -Y sign failed: %s", output);
    return -1;
  }
  if (agent_read_file(files->signature, signature, sizeof(signature)) <= 0 ||
      agent_write_file(files->body, request, signature) != 0) {
    agent_log_error("%s: no signature written", files->signature);
    return -1;
  }
  return 0;
}

int agent_http(const char *method, const char *url, const char *content_type, int send_body, int send_auth,
               const agent_http_files *files, int timeout_seconds, long *status, char *error, size_t error_size) {
  char output[1024];
  char timeout[16];
  char content_header[128];
  char body_argument[AGENT_PATH_MAX + 16];
  char auth_argument[AGENT_PATH_MAX + 16];
  const char *argv[32];
  size_t count = 0;
  char *end;

  snprintf(timeout, sizeof(timeout), "%d", timeout_seconds);
  argv[count++] = "curl";
  argv[count++] = "-sS";
  argv[count++] = "--proto";
  argv[count++] = "=http,https";
  argv[count++] = "--max-time";
  argv[count++] = timeout;
  argv[count++] = "-A";
  argv[count++] = AGENT_USER_AGENT;
  argv[count++] = "-D";
  argv[count++] = files->headers;
  argv[count++] = "-o";
  argv[count++] = files->reply;
  argv[count++] = "-w";
  argv[count++] = "%{http_code}";
  if (strcmp(method, "GET") != 0 && !(strcmp(method, "POST") == 0 && send_body)) {
    argv[count++] = "-X";
    argv[count++] = method;
  }
  if (send_body) {
    snprintf(content_header, sizeof(content_header), "Content-Type: %s", content_type);
    snprintf(body_argument, sizeof(body_argument), "@%s", files->body);
    argv[count++] = "-H";
    argv[count++] = content_header;
    argv[count++] = "--data-binary";
    argv[count++] = body_argument;
  }
  if (send_auth) {
    /* curl reads the header from the file, so the token isn't on its command line for others to see */
    snprintf(auth_argument, sizeof(auth_argument), "@%s", files->auth);
    argv[count++] = "-H";
    argv[count++] = auth_argument;
  }
  argv[count++] = url;
  argv[count] = 0;

  unlink(files->headers);
  unlink(files->reply);
  if (agent_run(argv, 0, output, sizeof(output), timeout_seconds + 10) != 0) {
    agent_trim_end(output);
    snprintf(error, error_size, "%s", output[0] != '\0' ? output : "no reply");
    return -1;
  }
  *status = strtol(output, &end, 10);
  if (end == output || *status < 100 || *status > 599) {
    agent_trim_end(output);
    snprintf(error, error_size, "no HTTP status: %s", output);
    return -1;
  }
  return 0;
}
