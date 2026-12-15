#include "agent.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* a line's value after name, to the end of the line, which may hold spaces */
static int agent_status_text(const char *line, const char *name, char *out, size_t out_size) {
  size_t length = strlen(name);

  if (strncmp(line, name, length) != 0) {
    return 0;
  }
  snprintf(out, out_size, "%.*s", (int)strcspn(line + length, "\r\n"), line + length);
  return 1;
}

/* one line of text for the status file */
static void agent_status_line(char *text) {
  for (; *text != '\0'; ++text) {
    if (*text == '\n' || *text == '\r') {
      *text = ' ';
    }
  }
}

int agent_status_load(const agent_config *config, agent_status *status) {
  char path[AGENT_PATH_MAX];
  char line[512];
  FILE *file;

  memset(status, 0, sizeof(*status));
  if (agent_path(path, sizeof(path), config, "agent.status") != 0) {
    return -1;
  }

  file = fopen(path, "r");
  if (file == 0) {
    return errno == ENOENT ? 0 : -1;
  }
  while (fgets(line, sizeof(line), file) != 0) {
    long long value;

    if (sscanf(line, "last_sample=%lld", &value) == 1) {
      status->last_sample = value;
    } else if (sscanf(line, "last_commit=%lld", &value) == 1) {
      status->last_commit = value;
    } else if (sscanf(line, "last_push_attempt=%lld", &value) == 1) {
      status->remote.last_attempt = value;
    } else if (sscanf(line, "last_push=%lld", &value) == 1) {
      status->remote.last_push = value;
    } else if (sscanf(line, "last_push_result=%15s", status->remote.result) == 1) {
      /* read */
    } else if (agent_status_text(line, "push_reason=", status->remote.reason, sizeof(status->remote.reason))) {
      /* read */
    } else if (sscanf(line, "hub_push_attempt=%lld", &value) == 1) {
      status->hub.last_attempt = value;
    } else if (sscanf(line, "hub_push=%lld", &value) == 1) {
      status->hub.last_push = value;
    } else if (sscanf(line, "hub_push_result=%15s", status->hub.result) == 1) {
      /* read */
    } else if (agent_status_text(line, "hub_push_reason=", status->hub.reason, sizeof(status->hub.reason))) {
      /* read */
    } else if (sscanf(line, "last_sign=%lld", &value) == 1) {
      status->last_sign = value;
    } else if (sscanf(line, "last_sign_result=%15s", status->last_sign_result) == 1) {
      /* read */
    } else if (sscanf(line, "last_compare=%lld", &value) == 1) {
      status->last_compare = value;
    } else if (sscanf(line, "docker_baseline=%lld", &value) == 1) {
      status->docker_baseline = value != 0;
    } else if (sscanf(line, "last_compare_boot=%63s", status->last_compare_boot) == 1) {
      /* read */
    }
  }
  fclose(file);
  return 0;
}

/* written to a temporary file and renamed, so readers never see half a file */
int agent_status_save(const agent_config *config, const agent_status *status) {
  char path[AGENT_PATH_MAX];
  char temporary[AGENT_PATH_MAX];
  agent_push_status remote = status->remote;
  agent_push_status hub = status->hub;
  FILE *file;

  agent_status_line(remote.reason);
  agent_status_line(hub.reason);
  if (agent_path(path, sizeof(path), config, "agent.status") != 0 ||
      agent_path(temporary, sizeof(temporary), config, "agent.status.tmp") != 0) {
    return -1;
  }

  file = fopen(temporary, "w");
  if (file == 0) {
    agent_log_error("%s: %s", temporary, strerror(errno));
    return -1;
  }
  fprintf(file, "last_sample=%lld\nlast_commit=%lld\nlast_push_attempt=%lld\nlast_push=%lld\nlast_push_result=%s\n",
          (long long)status->last_sample, (long long)status->last_commit, (long long)remote.last_attempt,
          (long long)remote.last_push, remote.result);
  fprintf(file, "push_reason=%s\n", remote.reason);
  fprintf(file, "hub_push_attempt=%lld\nhub_push=%lld\nhub_push_result=%s\nhub_push_reason=%s\n",
          (long long)hub.last_attempt, (long long)hub.last_push, hub.result, hub.reason);
  fprintf(file, "last_compare=%lld\nlast_compare_boot=%s\ndocker_baseline=%d\n", (long long)status->last_compare,
          status->last_compare_boot, status->docker_baseline);
  fprintf(file, "last_sign=%lld\nlast_sign_result=%s\n", (long long)status->last_sign, status->last_sign_result);
  if (fclose(file) != 0 || rename(temporary, path) != 0) {
    agent_log_error("%s: %s", path, strerror(errno));
    return -1;
  }
  return 0;
}

static void agent_print_time(const char *label, int64_t unix_seconds) {
  char text[32] = "never";
  time_t time_value = (time_t)unix_seconds;
  struct tm utc;

  if (unix_seconds != 0 && gmtime_r(&time_value, &utc) != 0) {
    strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
  }
  printf("%-14s%s\n", label, text);
}

static void agent_print_file(const char *label, const char *path) {
  char line[1024];
  FILE *file = fopen(path, "r");

  if (file == 0 || fgets(line, sizeof(line), file) == 0) {
    strcpy(line, "(missing)\n");
  }
  if (file != 0) {
    fclose(file);
  }
  printf("%-14s%s", label, line);
}

static void agent_print_push(const char *result_label, const char *reason_label, const agent_push_status *push) {
  if (push->result[0] == '\0' || strcmp(push->result, "skipped") == 0) {
    return;
  }
  printf("%-14s%s%s\n", result_label, push->result,
         strcmp(push->result, "rejected") == 0 ? " (paused: run `tig-agent push` once resolved)" : "");
  if (push->reason[0] != '\0') {
    printf("%-14s%s\n", reason_label, push->reason);
  }
}

/* exits non-zero only when the agent can't work at all, so it doubles as the updater's health check */
int agent_status_print(const agent_config *config) {
  char repository_path[AGENT_PATH_MAX];
  char key_path[AGENT_PATH_MAX];
  char head[512];
  agent_status status;
  agent_device device;
  agent_hub_link link;
  int have_device;
  int linked;
  tig_repository *repository;

  if (agent_path(repository_path, sizeof(repository_path), config, "repository") != 0 ||
      agent_path(key_path, sizeof(key_path), config, "keys/deploy_ed25519.pub") != 0) {
    return AGENT_EXIT_ERROR;
  }
  /* read only: opening with the device could commit the key to unsigned history */
  if (agent_open(config, 0, &repository) != 0) {
    return AGENT_EXIT_ERROR;
  }
  tig_repository_close(repository);
  have_device = agent_device_load(config, &device) == 0;
  linked = agent_hub_load(config, &link);
  agent_status_load(config, &status);

  {
    const char *argv[] = {"git", "-C", repository_path, "log", "-1", "--format=%h %cI %s", 0};

    if (agent_run(argv, 0, head, sizeof(head), 30) != 0) {
      strcpy(head, "(unknown)\n");
    }
  }

  {
    int major;
    int minor;
    int revision;

    tig_git_engine_version(&major, &minor, &revision);
    printf("%-14s%s (libtig %s, libgit2 %d.%d.%d)\n", "version", TIG_AGENT_VERSION, tig_version(), major, minor, revision);
  }
  printf("%-14s%s\n", "repository", repository_path);
  printf("%-14s%s", "head", head);
  printf("%-14s%s\n", "remote",
         config->remote[0] != '\0' ? config->remote : (linked > 0 ? "(none)" : "(none, kept local)"));
  if (config->remote[0] != '\0') {
    agent_print_time("last push", status.remote.last_push);
  }
  if (config->remote[0] != '\0') {
    agent_print_push("push result", "push reason", &status.remote);
  }
  if (linked > 0 && link.pending) {
    printf("%-14s%s (pending, run tig-agent link to resume or tig-agent unlink to cancel)\n", "hub", link.url);
  } else if (linked > 0) {
    char page[512];

    agent_hub_page_url(&link, page, sizeof(page));
    printf("%-14s%s\n", "hub", page);
    agent_print_time("hub push", status.hub.last_push);
    agent_print_push("hub result", "hub reason", &status.hub);
  } else {
    printf("%-14s%s\n", "hub", linked < 0 ? "(the link can't be read: run tig-agent unlink)" : "(not linked: see tig-agent link)");
  }
  agent_print_time("last sample", status.last_sample);
  agent_print_time("last compare", status.last_compare);
  agent_print_time("last commit", status.last_commit);
  if (config->notary[0] != '\0') {
    printf("%-14s%s (issuer %s)\n", "notary", config->notary, config->issuer);
    agent_print_time("last sign", status.last_sign);
    if (status.last_sign_result[0] != '\0') {
      printf("%-14s%s\n", "sign result", status.last_sign_result);
    }
  }
  printf("%-14s%s\n", "device", have_device ? device.fingerprint : "(missing: run tig-agent init)");
  /* the deploy key is only for a plain Git remote; the hub takes the signing key */
  if (config->remote[0] != '\0' || linked <= 0) {
    agent_print_file("deploy key", key_path);
  }
  return AGENT_EXIT_OK;
}
