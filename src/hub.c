/* The TiG hub (tig-hub docs/API.md): linking this device to a hub account, and pushing to it. The signing key that signs
   commits also signs the hub's token requests, so there is no deploy key to register and no password: `tig-agent link`
   enrols the key through the device authorisation grant (RFC 8628), and each push gets a token of a few minutes. Like
   notary.c it runs ssh-keygen, curl and git, so libtig needs none of it. */
#include "agent.h"

#include <ctype.h>
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define AGENT_HUB_TIMEOUT 30
#define AGENT_HUB_REPLY_MAX (64 * 1024)
#define AGENT_HUB_TOKEN_MAX 2048
#define AGENT_HUB_NAME_MAX 64
#define AGENT_HUB_NAMESPACE "tig-hub"

typedef enum agent_hub_result {
  AGENT_HUB_OK,
  AGENT_HUB_FAILED,
  AGENT_HUB_NOT_ENROLLED, /* the signing key isn't on any account */
  AGENT_HUB_NOT_FOUND     /* the entity isn't on the key's account */
} agent_hub_result;

int agent_hub_id_ok(const char *text, const char *prefix) {
  static const char crockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
  size_t prefix_length = strlen(prefix);
  size_t i;

  if (strncmp(text, prefix, prefix_length) != 0 || strlen(text) != prefix_length + 26) {
    return 0;
  }
  for (i = prefix_length; text[i] != '\0'; ++i) {
    if (strchr(crockford, text[i]) == 0) {
      return 0;
    }
  }
  return 1;
}

static int agent_hub_paths(const agent_config *config, char *directory, size_t directory_size, char *link_path,
                           size_t link_size) {
  return agent_path(directory, directory_size, config, "hub") != 0 ||
                 (link_path != 0 && agent_path(link_path, link_size, config, "hub/link") != 0)
             ? -1
             : 0;
}

static int agent_hub_directory(const agent_config *config, char *directory, size_t directory_size) {
  if (agent_hub_paths(config, directory, directory_size, 0, 0) != 0) {
    return -1;
  }
  if (mkdir(directory, 0700) != 0 && errno != EEXIST) {
    agent_log_error("%s: %s", directory, strerror(errno));
    return -1;
  }
  return 0;
}

int agent_hub_load(const agent_config *config, agent_hub_link *link) {
  char directory[AGENT_PATH_MAX];
  char path[AGENT_PATH_MAX];
  char text[1024];
  char *line;
  char *next;

  memset(link, 0, sizeof(*link));
  if (agent_hub_paths(config, directory, sizeof(directory), path, sizeof(path)) != 0) {
    return -1;
  }
  if (agent_read_file(path, text, sizeof(text)) < 0) {
    return errno == ENOENT ? 0 : -1;
  }
  for (line = text; line != 0; line = next) {
    next = strchr(line, '\n');
    if (next != 0) {
      *next++ = '\0';
    }
    if (strncmp(line, "url=", 4) == 0) {
      snprintf(link->url, sizeof(link->url), "%s", line + 4);
    } else if (strncmp(line, "entity=", 7) == 0) {
      snprintf(link->entity, sizeof(link->entity), "%s", line + 7);
    } else if (strncmp(line, "account=", 8) == 0) {
      snprintf(link->account, sizeof(link->account), "%s", line + 8);
    } else if (strcmp(line, "pending=1") == 0) {
      link->pending = 1;
    }
  }
  if (!agent_notary_url_ok(link->url) || !agent_hub_id_ok(link->account, "a_") ||
      ((!link->pending || link->entity[0] != '\0') && !agent_hub_id_ok(link->entity, "e_"))) {
    agent_log_error("%s is not a link to a hub; run tig-agent unlink, then link again", path);
    return -1;
  }
  return 1;
}

static int agent_hub_save(const agent_config *config, const agent_hub_link *link) {
  char directory[AGENT_PATH_MAX];
  char path[AGENT_PATH_MAX];
  char temporary[AGENT_PATH_MAX + 8];
  char text[512];

  if (agent_hub_directory(config, directory, sizeof(directory)) != 0 ||
      agent_hub_paths(config, directory, sizeof(directory), path, sizeof(path)) != 0) {
    return -1;
  }
  snprintf(temporary, sizeof(temporary), "%s.new", path);
  snprintf(text, sizeof(text), "url=%s\nentity=%s\naccount=%s\n%s", link->url, link->entity, link->account,
           link->pending ? "pending=1\n" : "");
  if (agent_write_file(temporary, text, 0) != 0) {
    return -1;
  }
  if (rename(temporary, path) != 0) {
    agent_log_error("%s: %s", path, strerror(errno));
    unlink(temporary);
    return -1;
  }
  return 0;
}

int agent_hub_git_url(const agent_hub_link *link, char *out, size_t out_size) {
  return snprintf(out, out_size, "%s/git/%s.git", link->url, link->entity) >= (int)out_size ? -1 : 0;
}

int agent_hub_page_url(const agent_hub_link *link, char *out, size_t out_size) {
  return snprintf(out, out_size, "%s/e/%s", link->url, link->entity) >= (int)out_size ? -1 : 0;
}

int agent_hub_basic_auth(const char *token, char *out, size_t out_size) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char plain[AGENT_HUB_TOKEN_MAX + 8];
  size_t length;
  size_t used;
  size_t i;

  if (snprintf(plain, sizeof(plain), "tig:%s", token) >= (int)sizeof(plain)) {
    return -1;
  }
  length = strlen(plain);
  if (out_size < 7 + (length + 2) / 3 * 4) {
    return -1;
  }
  strcpy(out, "Basic ");
  used = 6;
  for (i = 0; i < length; i += 3) {
    unsigned long group = (unsigned long)(unsigned char)plain[i] << 16;

    if (i + 1 < length) {
      group |= (unsigned long)(unsigned char)plain[i + 1] << 8;
    }
    if (i + 2 < length) {
      group |= (unsigned long)(unsigned char)plain[i + 2];
    }
    out[used++] = alphabet[(group >> 18) & 63];
    out[used++] = alphabet[(group >> 12) & 63];
    out[used++] = i + 1 < length ? alphabet[(group >> 6) & 63] : '=';
    out[used++] = i + 2 < length ? alphabet[group & 63] : '=';
  }
  out[used] = '\0';
  return 0;
}

/* text as a JSON string, with its quotes */
static int agent_json_string(const char *text, char *out, size_t out_size) {
  size_t used = 0;
  size_t i;

  if (out_size < 3) {
    return -1;
  }
  out[used++] = '"';
  for (i = 0; text[i] != '\0'; ++i) {
    unsigned char c = (unsigned char)text[i];

    if (used + 8 >= out_size) {
      return -1;
    }
    if (c == '"' || c == '\\') {
      out[used++] = '\\';
      out[used++] = (char)c;
    } else if (c < 0x20) {
      used += (size_t)snprintf(out + used, out_size - used, "\\u%04x", c);
    } else {
      out[used++] = (char)c;
    }
  }
  out[used++] = '"';
  out[used] = '\0';
  return 0;
}

/* a string field of a JSON reply; empty if it has none */
static const char *agent_json_text(const tig_node *reply, const char *name) {
  const char *text = tig_node_text(tig_node_get(reply, name));

  return text != 0 ? text : "";
}

/* whether text is fit to show on a terminal: printable ASCII only, so a hub can't send escape sequences */
static int agent_printable(const char *text) {
  size_t i;

  for (i = 0; text[i] != '\0'; ++i) {
    if (!isprint((unsigned char)text[i])) {
      return 0;
    }
  }
  return i > 0;
}

/* the hub's {"error", "message"} as one line for people */
static void agent_hub_error(const tig_node *reply, long status, char *out, size_t out_size) {
  const char *code = agent_json_text(reply, "error");
  const char *message = agent_json_text(reply, "message");

  if (code[0] == '\0' && message[0] == '\0') {
    snprintf(out, out_size, "the hub returned %ld", status);
  } else {
    snprintf(out, out_size, "the hub returned %ld %s: %s", status, code, message);
  }
}

/* one call to the hub's REST API, with a JSON body if json is set and an api token if token is set. On 0, *reply is
   the reply's JSON (or 0 if it had none) for the caller to free; on -1 the hub couldn't be reached, and reason says
   why. */
static int agent_hub_call(const char *directory, const char *method, const char *url, const char *token,
                          const char *json, long *status, tig_node **reply, char *reason, size_t reason_size) {
  agent_http_files files;
  char *text;
  long length;
  int result = -1;

  *reply = 0;
  text = (char *)malloc(AGENT_HUB_REPLY_MAX + 1);
  if (text == 0 || agent_http_files_open(&files, directory) != 0) {
    free(text);
    snprintf(reason, reason_size, "cannot prepare a request to the hub");
    return -1;
  }
  if ((json != 0 && agent_write_file(files.body, json, 0) != 0) ||
      (token != 0 && agent_write_file(files.auth, "Authorization: Bearer ", token) != 0)) {
    snprintf(reason, reason_size, "cannot prepare a request to the hub");
  } else if (agent_http(method, url, "application/json", json != 0, token != 0, &files, AGENT_HUB_TIMEOUT, status,
                        reason, reason_size) == 0) {
    length = agent_read_file(files.reply, text, AGENT_HUB_REPLY_MAX + 1);
    if (length > 0 && length <= AGENT_HUB_REPLY_MAX && tig_node_parse(text, (size_t)length, reply) != TIG_OK) {
      *reply = 0;
    }
    result = 0;
  }
  agent_http_files_remove(&files);
  free(text);
  return result;
}

/* a token for scope (api, pull or push; entity is for pull and push), from a request signed by the signing key
   (API.md, "Tokens"). A 422 means the device's clock is out, so the request is made again once, with the time from
   the hub's Date header, as with the notary. */
static agent_hub_result agent_hub_token(const char *directory, const agent_device *device, const char *url,
                                        const char *scope, const char *entity, char *token, size_t token_size,
                                        char *reason, size_t reason_size) {
  agent_http_files files;
  char endpoint[512];
  char *text;
  int64_t seconds = (int64_t)time(0);
  agent_hub_result result = AGENT_HUB_FAILED;
  int attempt;

  snprintf(reason, reason_size, "cannot ask the hub for a token");
  text = (char *)malloc(AGENT_HUB_REPLY_MAX + 1);
  if (text == 0 || agent_http_files_open(&files, directory) != 0) {
    free(text);
    return AGENT_HUB_FAILED;
  }
  snprintf(endpoint, sizeof(endpoint), "%s/api/v1/token", url);

  for (attempt = 0; attempt < 2; ++attempt) {
    char time_text[32];
    char request[2048];
    tig_node *reply = 0;
    long status = 0;
    long length;

    agent_format_time(seconds * 1000, time_text, sizeof(time_text));
    if (snprintf(request, sizeof(request), "TiG-Token-Request: 1\nKey: %s\nTime: %s\nScope: %s\n%s%s%s",
                 device->public_key, time_text, scope, entity != 0 ? "Entity: " : "", entity != 0 ? entity : "",
                 entity != 0 ? "\n" : "") >= (int)sizeof(request) ||
        agent_sign_request(device->key_path, AGENT_HUB_NAMESPACE, &files, request) != 0) {
      break;
    }
    if (agent_http("POST", endpoint, "text/plain", 1, 0, &files, AGENT_HUB_TIMEOUT, &status, reason, reason_size) != 0) {
      break;
    }
    length = agent_read_file(files.reply, text, AGENT_HUB_REPLY_MAX + 1);
    if (length > 0 && length <= AGENT_HUB_REPLY_MAX && tig_node_parse(text, (size_t)length, &reply) != TIG_OK) {
      reply = 0;
    }

    if (status == 200) {
      const char *value = agent_json_text(reply, "token");

      if (value[0] != '\0' && strlen(value) < token_size && agent_printable(value)) {
        strcpy(token, value);
        result = AGENT_HUB_OK;
      } else {
        snprintf(reason, reason_size, "the hub's token reply has no token");
      }
      tig_node_free(reply);
      break;
    }
    agent_hub_error(reply, status, reason, reason_size);
    if (status == 422 && attempt == 0) {
      char date[64];
      int64_t hub_time;

      agent_http_header(files.headers, "date:", date, sizeof(date));
      hub_time = agent_http_date(date);
      tig_node_free(reply);
      if (hub_time < 0) {
        break;
      }
      agent_log_warning("the clock is %lld seconds from the hub's; asking again with its time",
                        (long long)(seconds - hub_time));
      seconds = hub_time;
      continue;
    }
    if (status == 401 && strcmp(agent_json_text(reply, "error"), "not_enrolled") == 0) {
      result = AGENT_HUB_NOT_ENROLLED;
    } else if (status == 403 && strcmp(agent_json_text(reply, "error"), "wrong_account") == 0) {
      result = AGENT_HUB_NOT_FOUND;
    }
    tig_node_free(reply);
    break;
  }

  agent_http_files_remove(&files);
  free(text);
  return result;
}

/* this machine's name, for the hub's device list and the repository's name there; never put in a repository */
static void agent_machine_name(char *out, size_t out_size) {
  char host[256];
  size_t length;
  size_t i;

  if (gethostname(host, sizeof(host)) != 0) {
    host[0] = '\0';
  }
  host[sizeof(host) - 1] = '\0';
  length = strcspn(host, ".");
  if (length > AGENT_HUB_NAME_MAX) {
    length = AGENT_HUB_NAME_MAX;
  }
  host[length] = '\0';
  for (i = 0; i < length; ++i) {
    if (!isprint((unsigned char)host[i])) {
      host[i] = '-';
    }
  }
  snprintf(out, out_size, "%s", length > 0 ? host : "Linux machine");
}

/* enrols the signing key on an account: asks for a code, shows where to approve it, and waits until someone does
   (API.md, "Enrolment"). The account goes in account. */
static int agent_hub_enrol(const char *directory, const agent_device *device, const char *url, const char *name,
                           char *account, size_t account_size) {
  char endpoint[512];
  char json[2048];
  char key_json[1100];
  char client_json[160];
  char name_json[400];
  char reason[512];
  char device_code[256];
  tig_node *reply;
  long status;
  long interval;
  time_t deadline;

  if (agent_json_string(device->public_key, key_json, sizeof(key_json)) != 0 ||
      agent_json_string("tig-agent " TIG_AGENT_VERSION, client_json, sizeof(client_json)) != 0 ||
      agent_json_string(name, name_json, sizeof(name_json)) != 0) {
    return -1;
  }
  snprintf(json, sizeof(json), "{\"key\": %s, \"client\": %s, \"label\": %s}", key_json, client_json, name_json);
  snprintf(endpoint, sizeof(endpoint), "%s/api/v1/device/code", url);
  if (agent_hub_call(directory, "POST", endpoint, 0, json, &status, &reply, reason, sizeof(reason)) != 0) {
    fprintf(stderr, "tig-agent: cannot reach the hub at %s: %s\n", url, reason);
    return -1;
  }
  if (status != 200) {
    agent_hub_error(reply, status, reason, sizeof(reason));
    fprintf(stderr, "tig-agent: the hub at %s did not start linking: %s\n", url, reason);
    tig_node_free(reply);
    return -1;
  }

  {
    const char *code = agent_json_text(reply, "device_code");
    const char *user_code = agent_json_text(reply, "user_code");
    const char *address = agent_json_text(reply, "verification_uri_complete");
    const char *expires = agent_json_text(reply, "expires_in");
    const char *wait = agent_json_text(reply, "interval");
    long expires_in = atol(expires);

    interval = atol(wait);
    if (!agent_printable(code) || strlen(code) >= sizeof(device_code) || !agent_printable(user_code) ||
        !agent_printable(address) || expires_in <= 0) {
      fprintf(stderr, "tig-agent: the hub at %s sent an unusable reply\n", url);
      tig_node_free(reply);
      return -1;
    }
    if (interval < 1) {
      interval = 5;
    }
    strcpy(device_code, code);
    deadline = time(0) + expires_in;
    printf("To link this machine to your TiG hub account, open this on any phone or computer:\n\n"
           "  %s\n\n"
           "and check that it shows the code %s. Waiting for you to approve it (the code expires in %ld minutes)...\n",
           address, user_code, (expires_in + 59) / 60);
    fflush(stdout);
  }
  tig_node_free(reply);

  {
    char code_json[300];

    if (agent_json_string(device_code, code_json, sizeof(code_json)) != 0) {
      return -1;
    }
    snprintf(json, sizeof(json), "{\"device_code\": %s}", code_json);
  }
  snprintf(endpoint, sizeof(endpoint), "%s/api/v1/device/token", url);

  while (time(0) < deadline) {
    const char *error;

    sleep((unsigned int)interval);
    /* a hub that can't be reached for a moment is asked again, until the code expires */
    if (agent_hub_call(directory, "POST", endpoint, 0, json, &status, &reply, reason, sizeof(reason)) != 0) {
      continue;
    }
    if (status == 200) {
      const char *value = agent_json_text(reply, "account");
      int ok = agent_hub_id_ok(value, "a_") && strlen(value) < account_size;

      if (ok) {
        strcpy(account, value);
      } else {
        fprintf(stderr, "tig-agent: the hub at %s approved the link but named no account\n", url);
      }
      tig_node_free(reply);
      return ok ? 0 : -1;
    }
    error = agent_json_text(reply, "error");
    if (strcmp(error, "authorization_pending") == 0) {
      tig_node_free(reply);
      continue;
    }
    if (strcmp(error, "slow_down") == 0) {
      interval += 5;
      tig_node_free(reply);
      continue;
    }
    if (strcmp(error, "access_denied") == 0) {
      fprintf(stderr, "tig-agent: the link was refused on the hub\n");
    } else if (strcmp(error, "expired_token") == 0) {
      fprintf(stderr, "tig-agent: the code expired before it was approved; run tig-agent link again\n");
    } else {
      agent_hub_error(reply, status, reason, sizeof(reason));
      fprintf(stderr, "tig-agent: linking failed: %s\n", reason);
    }
    tig_node_free(reply);
    return -1;
  }
  fprintf(stderr, "tig-agent: the code expired before it was approved; run tig-agent link again\n");
  return -1;
}

/* 1 if the entity is on the account, 0 if not, -1 if the hub couldn't say */
static int agent_hub_has_entity(const char *directory, const char *url, const char *token, const char *entity) {
  char endpoint[512];
  char reason[512];
  tig_node *reply;
  long status;

  snprintf(endpoint, sizeof(endpoint), "%s/api/v1/entities/%s", url, entity);
  if (agent_hub_call(directory, "GET", endpoint, token, 0, &status, &reply, reason, sizeof(reason)) != 0) {
    fprintf(stderr, "tig-agent: cannot reach the hub at %s: %s\n", url, reason);
    return -1;
  }
  tig_node_free(reply);
  if (status == 200) {
    return 1;
  }
  if (status == 404) {
    return 0;
  }
  fprintf(stderr, "tig-agent: the hub at %s returned %ld for %s\n", url, status, entity);
  return -1;
}

/* makes an entity with an empty repository, which the first push fills (API.md, "Entities") */
static int agent_hub_create_entity(const char *directory, const char *url, const char *token, const char *name,
                                   char *entity, size_t entity_size) {
  char endpoint[512];
  char json[512];
  char name_json[400];
  char reason[512];
  tig_node *reply;
  long status;
  int result = -1;

  if (agent_json_string(name, name_json, sizeof(name_json)) != 0) {
    return -1;
  }
  snprintf(json, sizeof(json), "{\"name\": %s}", name_json);
  snprintf(endpoint, sizeof(endpoint), "%s/api/v1/entities", url);
  if (agent_hub_call(directory, "POST", endpoint, token, json, &status, &reply, reason, sizeof(reason)) != 0) {
    fprintf(stderr, "tig-agent: cannot reach the hub at %s: %s\n", url, reason);
    return -1;
  }
  if (status == 201) {
    const char *id = agent_json_text(reply, "id");

    if (agent_hub_id_ok(id, "e_") && strlen(id) < entity_size) {
      strcpy(entity, id);
      result = 0;
    } else {
      fprintf(stderr, "tig-agent: the hub at %s made a repository but sent no usable ID\n", url);
    }
  } else {
    agent_hub_error(reply, status, reason, sizeof(reason));
    fprintf(stderr, "tig-agent: the hub at %s did not make a repository: %s\n", url, reason);
  }
  tig_node_free(reply);
  return result;
}

/* Called under the agent lock, together with the change to hub/link. */
static void agent_hub_reset_status(const agent_config *config) {
  agent_status status;

  agent_status_load(config, &status);
  memset(&status.hub, 0, sizeof(status.hub));
  agent_status_save(config, &status);
}

static int agent_hub_store_link(const agent_config *config, const agent_hub_link *link) {
  int result;
  int lock = agent_lock(config);

  if (lock < 0) {
    return -1;
  }
  if (!link->pending) {
    /* An unlink while the hub was creating the repository cancels the pending link. */
    agent_hub_link saved;

    if (agent_hub_load(config, &saved) != 1 || !saved.pending || strcmp(saved.url, link->url) != 0 ||
        strcmp(saved.account, link->account) != 0) {
      agent_unlock(lock);
      agent_log_error("the pending link to %s has changed", link->url);
      return -1;
    }
  }
  result = agent_hub_save(config, link);
  if (result == 0) {
    agent_hub_reset_status(config);
  }
  agent_unlock(lock);
  return result;
}

static long agent_commit_count(const agent_config *config) {
  char repository[AGENT_PATH_MAX];
  char output[64];
  const char *argv[] = {"git", "-C", repository, "rev-list", "--count", "HEAD", 0};

  if (agent_path(repository, sizeof(repository), config, "repository") != 0 ||
      agent_run(argv, 0, output, sizeof(output), 60) != 0) {
    return -1;
  }
  return atol(output);
}

/* whether this is the user the data directory belongs to: as anyone else, e.g. root, the files written here would be
   theirs, and the agent couldn't read them */
static int agent_owner_ok(const agent_config *config, const char *command) {
  struct stat info;

  if (stat(config->data_dir, &info) == 0 && info.st_uid != geteuid()) {
    struct passwd *owner = getpwuid(info.st_uid);

    fprintf(stderr, "tig-agent: %s belongs to another user; run this as that user: sudo -u %s tig-agent %s\n",
            config->data_dir, owner != 0 ? owner->pw_name : "tig", command);
    return 0;
  }
  return 1;
}

int agent_hub_link_command(const agent_config *config, const char *url_argument) {
  char directory[AGENT_PATH_MAX];
  char url[256];
  char name[AGENT_HUB_NAME_MAX + 1];
  char token[AGENT_HUB_TOKEN_MAX];
  char reason[512];
  char page[512];
  agent_hub_link link;
  agent_device device;
  int linked;
  int enrol = 1;
  long commits;

  if (snprintf(url, sizeof(url), "%s", url_argument != 0 ? url_argument : AGENT_DEFAULT_HUB) >= (int)sizeof(url)) {
    fprintf(stderr, "tig-agent: the hub's address is too long\n");
    return AGENT_EXIT_USAGE;
  }
  while (strlen(url) > 0 && url[strlen(url) - 1] == '/') {
    url[strlen(url) - 1] = '\0';
  }
  if (!agent_notary_url_ok(url)) {
    fprintf(stderr, "tig-agent: \"%s\" is not a hub's address: it must be https://, or http:// to this machine\n", url);
    return AGENT_EXIT_USAGE;
  }
  if (!agent_owner_ok(config, "link")) {
    return AGENT_EXIT_ERROR;
  }
  if (agent_device_load(config, &device) != 0 || agent_hub_directory(config, directory, sizeof(directory)) != 0) {
    return AGENT_EXIT_ERROR;
  }
  agent_machine_name(name, sizeof(name));

  linked = agent_hub_load(config, &link);
  if (linked < 0) {
    return AGENT_EXIT_ERROR;
  }
  if (linked && link.pending && url_argument == 0) {
    snprintf(url, sizeof(url), "%s", link.url);
  }
  if (linked && strcmp(link.url, url) != 0) {
    fprintf(stderr, "tig-agent: this machine is linked to the hub at %s; run tig-agent unlink first\n", link.url);
    return AGENT_EXIT_ERROR;
  }
  if (linked) {
    switch (agent_hub_token(directory, &device, url, "api", 0, token, sizeof(token), reason, sizeof(reason))) {
      case AGENT_HUB_OK:
        if (link.pending) {
          enrol = 0;
          break;
        }
        agent_hub_page_url(&link, page, sizeof(page));
        printf("This machine is already linked to %s:\n\n  %s\n", url, page);
        return AGENT_EXIT_OK;
      case AGENT_HUB_NOT_ENROLLED:
        /* its key was removed from the account: link it again, and keep its repository if the account still has it */
        break;
      default:
        fprintf(stderr, "tig-agent: cannot check the link to %s: %s\n", url, reason);
        return AGENT_EXIT_ERROR;
    }
  } else {
    snprintf(link.url, sizeof(link.url), "%s", url);
  }

  if (enrol) {
    if (agent_hub_enrol(directory, &device, url, name, link.account, sizeof(link.account)) != 0) {
      return AGENT_EXIT_ERROR;
    }
    /* Approval has already enrolled the key. Keep enough to resume or unlink even if the next request fails. */
    link.pending = 1;
    if (agent_hub_store_link(config, &link) != 0) {
      fprintf(stderr, "tig-agent: cannot save the enrolment. Remove this machine's key at %s/settings/keys\n", url);
      return AGENT_EXIT_ERROR;
    }
    printf("\nEnrolled this machine on %s as \"%s\" (%s).\n", url, name, device.fingerprint);

    if (agent_hub_token(directory, &device, url, "api", 0, token, sizeof(token), reason, sizeof(reason)) != AGENT_HUB_OK) {
      fprintf(stderr, "tig-agent: cannot get a token from the hub: %s\n", reason);
      goto pending;
    }
  }
  if (link.entity[0] != '\0') {
    int has = agent_hub_has_entity(directory, url, token, link.entity);

    if (has < 0) {
      goto pending;
    }
    if (has) {
      printf("Pushing to its repository there, as before.\n");
    } else {
      printf("The account has no repository %s, so a new one is made.\n", link.entity);
      link.entity[0] = '\0';
    }
  }
  if (link.entity[0] == '\0') {
    if (agent_hub_create_entity(directory, url, token, name, link.entity, sizeof(link.entity)) != 0) {
      goto pending;
    }
    printf("Made the repository \"%s\" on the hub.\n", name);
  }

  link.pending = 0;
  if (agent_hub_store_link(config, &link) != 0) {
    return AGENT_EXIT_ERROR;
  }

  commits = agent_commit_count(config);
  if (commits > 0) {
    printf("Pushing its history (%ld commit%s)...\n", commits, commits == 1 ? "" : "s");
  } else {
    printf("Pushing...\n");
  }
  fflush(stdout);
  /* Only an explicit push resumes a rejected remote. The new hub has a fresh status. */
  agent_sync(config, 0);

  agent_hub_page_url(&link, page, sizeof(page));
  {
    agent_status status;

    agent_status_load(config, &status);
    if (strcmp(status.hub.result, "ok") == 0) {
      printf("\nDone. The repository is at\n\n  %s\n\ntig-agentd pushes there from now on.\n", page);
      if (strcmp(status.remote.result, "rejected") == 0) {
        printf("The configured remote is still paused. Run tig-agent push once the rejection is resolved.\n");
      }
      return AGENT_EXIT_OK;
    }
    printf("\nThe link is made, but the first push %s: %s\n"
           "tig-agentd tries again at its next push, or run tig-agent push. The repository is at\n\n  %s\n",
           strcmp(status.hub.result, "rejected") == 0 ? "was rejected" : "failed",
           status.hub.reason[0] != '\0' ? status.hub.reason : "see the log above", page);
    return strcmp(status.hub.result, "rejected") == 0 ? AGENT_EXIT_PUSH_REJECTED : AGENT_EXIT_ERROR;
  }

pending:
  fprintf(stderr, "tig-agent: linking is pending. Run tig-agent link to resume or tig-agent unlink to remove the key.\n");
  return AGENT_EXIT_ERROR;
}

/* the fingerprint as a path segment: SHA256:ab/c+d= has / and + */
static void agent_escape_segment(const char *text, char *out, size_t out_size) {
  size_t used = 0;
  size_t i;

  for (i = 0; text[i] != '\0' && used + 4 < out_size; ++i) {
    unsigned char c = (unsigned char)text[i];

    if (isalnum(c) || c == ':' || c == '-' || c == '_' || c == '.') {
      out[used++] = (char)c;
    } else {
      used += (size_t)snprintf(out + used, out_size - used, "%%%02X", c);
    }
  }
  out[used] = '\0';
}

int agent_hub_unlink_command(const agent_config *config) {
  char directory[AGENT_PATH_MAX];
  char link_path[AGENT_PATH_MAX];
  char repository[AGENT_PATH_MAX];
  char token[AGENT_HUB_TOKEN_MAX];
  char reason[512] = "this machine's key can't be read";
  char page[512];
  agent_hub_link link;
  agent_device device;
  int key_removed = 0;
  int linked;
  int lock;

  if (!agent_owner_ok(config, "unlink")) {
    return AGENT_EXIT_ERROR;
  }
  linked = agent_hub_load(config, &link);
  if (linked == 0) {
    printf("This machine is not linked to a hub.\n");
    return AGENT_EXIT_OK;
  }
  if (agent_hub_paths(config, directory, sizeof(directory), link_path, sizeof(link_path)) != 0 ||
      agent_path(repository, sizeof(repository), config, "repository") != 0) {
    return AGENT_EXIT_ERROR;
  }

  /* takes the device's signing key off the account, so the hub gives it no more tokens; a link that can't be read is still
     removed, as there is no account to ask */
  if (linked > 0 && agent_device_load(config, &device) == 0) {
    agent_hub_result got = agent_hub_token(directory, &device, link.url, "api", 0, token, sizeof(token), reason,
                                           sizeof(reason));

    if (got == AGENT_HUB_NOT_ENROLLED) {
      key_removed = 1;
    } else if (got == AGENT_HUB_OK) {
      char escaped[256];
      char endpoint[700];
      tig_node *reply;
      long status;

      agent_escape_segment(device.fingerprint, escaped, sizeof(escaped));
      snprintf(endpoint, sizeof(endpoint), "%s/api/v1/keys/%s", link.url, escaped);
      if (agent_hub_call(directory, "DELETE", endpoint, token, 0, &status, &reply, reason, sizeof(reason)) == 0) {
        key_removed = status == 204 || status == 404;
        if (!key_removed) {
          agent_hub_error(reply, status, reason, sizeof(reason));
        }
        tig_node_free(reply);
      }
    }
  }

  lock = agent_lock(config);
  if (lock < 0) {
    return AGENT_EXIT_ERROR;
  }
  if (unlink(link_path) != 0 && errno != ENOENT) {
    agent_log_error("%s: %s", link_path, strerror(errno));
    agent_unlock(lock);
    return AGENT_EXIT_ERROR;
  }
  if (linked < 0 || !link.pending || link.entity[0] != '\0') {
    agent_set_git_remote(repository, "hub", "");
  }
  agent_hub_reset_status(config);
  agent_unlock(lock);

  if (linked < 0) {
    printf("Removed the link to the hub, which could not be read.\n");
    return AGENT_EXIT_OK;
  }
  if (link.pending) {
    printf("Cancelled the pending link to %s.\n", link.url);
  } else {
    agent_hub_page_url(&link, page, sizeof(page));
    printf("Unlinked this machine from %s. Its repository stays on the hub, at\n\n  %s\n", link.url, page);
  }
  if (!key_removed) {
    printf("\nThe hub could not be asked to remove this machine's key (%s). Remove it from the account at\n\n"
           "  %s/settings/keys\n",
           reason, link.url);
  }
  return AGENT_EXIT_OK;
}

agent_push_result agent_hub_push(const agent_config *config, char *reason, size_t reason_size) {
  char directory[AGENT_PATH_MAX];
  char repository[AGENT_PATH_MAX];
  char git_url[512];
  char token[AGENT_HUB_TOKEN_MAX];
  char authorization[AGENT_HUB_TOKEN_MAX * 2];
  char header_key[600];
  char header_value[AGENT_HUB_TOKEN_MAX * 2 + 64];
  char page[512];
  agent_hub_link link;
  agent_device device;
  int linked = agent_hub_load(config, &link);

  reason[0] = '\0';
  if (linked == 0 || (linked > 0 && link.pending)) {
    return AGENT_PUSH_SKIPPED;
  }
  if (linked < 0) {
    snprintf(reason, reason_size, "the link to the hub can't be read; run tig-agent unlink, then link");
    return AGENT_PUSH_FAILED;
  }
  if (agent_path(repository, sizeof(repository), config, "repository") != 0 ||
      agent_hub_directory(config, directory, sizeof(directory)) != 0 || agent_device_load(config, &device) != 0 ||
      agent_hub_git_url(&link, git_url, sizeof(git_url)) != 0 || agent_hub_page_url(&link, page, sizeof(page)) != 0) {
    snprintf(reason, reason_size, "cannot prepare the push to the hub");
    return AGENT_PUSH_FAILED;
  }

  switch (agent_hub_token(directory, &device, link.url, "push", link.entity, token, sizeof(token), reason,
                          reason_size)) {
    case AGENT_HUB_OK:
      break;
    case AGENT_HUB_NOT_ENROLLED:
      snprintf(reason, reason_size, "this machine's key is no longer on the hub account; run tig-agent link to link it "
                                    "again");
      agent_log_warning("cannot push to %s: %s", page, reason);
      return AGENT_PUSH_FAILED;
    case AGENT_HUB_NOT_FOUND:
      snprintf(reason, reason_size, "the hub account has no repository %s; run tig-agent unlink, then link",
               link.entity);
      agent_log_warning("cannot push to %s: %s", page, reason);
      return AGENT_PUSH_FAILED;
    default:
      agent_log_warning("cannot push to %s: %s", page, reason);
      return AGENT_PUSH_FAILED;
  }

  if (agent_set_git_remote(repository, "hub", git_url) < 0 ||
      agent_hub_basic_auth(token, authorization, sizeof(authorization)) != 0) {
    snprintf(reason, reason_size, "cannot prepare the push to the hub");
    return AGENT_PUSH_FAILED;
  }

  /* the token goes to Git in its environment, which only this user can read, and only for the hub's address; it is
     never written to the repository's configuration. No credential helper is asked, so nothing is stored or prompted. */
  snprintf(header_key, sizeof(header_key), "GIT_CONFIG_KEY_0=http.%s.extraHeader", git_url);
  snprintf(header_value, sizeof(header_value), "GIT_CONFIG_VALUE_0=Authorization: %s", authorization);
  {
    const char *env[] = {"GIT_TERMINAL_PROMPT=0",   "GIT_CONFIG_COUNT=2", header_key, header_value,
                         "GIT_CONFIG_KEY_1=credential.helper", "GIT_CONFIG_VALUE_1=", 0};

    return agent_git_push(repository, "hub", page, env, reason, reason_size);
  }
}
