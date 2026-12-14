#include "agent.h"

#include <stdio.h>
#include <string.h>

#define AGENT_GIT_TIMEOUT 30
#define AGENT_PUSH_TIMEOUT 300
#define AGENT_HUB_PREFIX "tig-hub: "

static void agent_trim_newlines(char *text) {
  size_t length = strlen(text);

  while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == '\r')) {
    text[--length] = '\0';
  }
}

int agent_set_git_remote(const char *repository_path, const char *name, const char *url) {
  char current[1024];
  char output[1024];
  int has_remote;

  {
    const char *argv[] = {"git", "-C", repository_path, "remote", "get-url", name, 0};

    has_remote = agent_run(argv, 0, current, sizeof(current), AGENT_GIT_TIMEOUT) == 0;
    agent_trim_newlines(current);
  }

  if (url[0] == '\0') {
    const char *argv[] = {"git", "-C", repository_path, "remote", "remove", name, 0};

    if (!has_remote) {
      return 0;
    }
    if (agent_run(argv, 0, output, sizeof(output), AGENT_GIT_TIMEOUT) != 0) {
      agent_log_error("cannot remove remote %s: %s", name, output);
      return -1;
    }
    return 1;
  }

  if (has_remote && strcmp(current, url) == 0) {
    return 0;
  }

  {
    const char *argv[] = {"git", "-C", repository_path, "remote", has_remote ? "set-url" : "add", name, url, 0};

    if (agent_run(argv, 0, output, sizeof(output), AGENT_GIT_TIMEOUT) != 0) {
      agent_log_error("cannot set remote %s to %s: %s", name, url, output);
      return -1;
    }
  }
  return 1;
}

/* makes the repository's origin match the configured remote */
int agent_configure_remote(const agent_config *config) {
  char repository_path[AGENT_PATH_MAX];
  int changed;

  if (agent_path(repository_path, sizeof(repository_path), config, "repository") != 0) {
    return -1;
  }
  changed = agent_set_git_remote(repository_path, "origin", config->remote);
  if (changed < 0) {
    return -1;
  }
  if (changed > 0) {
    if (config->remote[0] == '\0') {
      agent_log_info("no remote configured; the repository is no longer pushed there");
    } else {
      agent_log_info("pushing to %s", config->remote);
    }
  }
  return 0;
}

/* `git push --porcelain` starts each rejected ref's line with "!" */
static int agent_push_was_rejected(const char *output) {
  return strncmp(output, "!\t", 2) == 0 || strstr(output, "\n!\t") != 0;
}

/* the rest of the first line holding marker, e.g. after "tig-hub: reject "; 0 if no line has it */
static int agent_line_after(const char *output, const char *marker, char *out, size_t out_size) {
  const char *found = strstr(output, marker);
  size_t length;

  if (found == 0) {
    return 0;
  }
  found += strlen(marker);
  length = strcspn(found, "\r\n");
  /* Git pads what the server says with spaces, to clear the rest of a terminal's line */
  while (length > 0 && (found[length - 1] == ' ' || found[length - 1] == '\t')) {
    --length;
  }
  snprintf(out, out_size, "%.*s", (int)length, found);
  return 1;
}

/* why a push was rejected, from Git's porcelain output: the summary of the first rejected ref, e.g.
   "[rejected] (fetch first)" */
static void agent_rejection(const char *output, char *out, size_t out_size) {
  const char *line = strncmp(output, "!\t", 2) == 0 ? output : strstr(output, "\n!\t") + 1;
  const char *summary = strchr(line + 2, '\t');
  size_t length;

  if (summary == 0) {
    summary = line + 2;
  } else {
    ++summary;
  }
  length = strcspn(summary, "\r\n");
  snprintf(out, out_size, "%.*s", (int)length, summary);
}

/* the last line Git wrote that says something, e.g. "fatal: unable to access ...: The requested URL returned error:
   503", without the "remote: " Git puts before what the server said */
static void agent_last_line(const char *output, char *out, size_t out_size) {
  const char *end = output + strlen(output);

  while (end > output) {
    const char *start = end;
    size_t length;

    while (start > output && start[-1] != '\n') {
      --start;
    }
    length = (size_t)(end - start);
    while (length > 0 && (start[length - 1] == '\r' || start[length - 1] == '\n' || start[length - 1] == ' ')) {
      --length;
    }
    if (length > 0 && strncmp(start, "Done", 4) != 0) {
      if (strncmp(start, "remote: ", 8) == 0) {
        start += 8;
        length -= 8;
      }
      snprintf(out, out_size, "%.*s", (int)length, start);
      return;
    }
    end = start > output ? start - 1 : output;
  }
  snprintf(out, out_size, "git push failed");
}

/* pushes HEAD to main, fast-forward only: TiG history is never force-pushed. The notary's signature tags go with it
   (COMMITS.md, "Signing"); they are only ever added, and a tag that is already there is left as it is. */
agent_push_result agent_git_push(const char *repository_path, const char *remote, const char *label,
                                 const char *const *env, char *reason, size_t reason_size) {
  char output[8192];
  int status;
  const char *argv[] = {"git", "-C", repository_path, "push",
                        "--porcelain",           remote,
                        "HEAD:refs/heads/main",  "refs/tags/tig/sig/*:refs/tags/tig/sig/*",
                        0};

  reason[0] = '\0';
  status = agent_run(argv, env, output, sizeof(output), AGENT_PUSH_TIMEOUT);
  agent_trim_newlines(output);

  if (status == 0) {
    return AGENT_PUSH_OK;
  }
  /* the hub rejects the whole push when its checks fail, and also when they couldn't run, which is no rejection: the
     push is retried as for any other failure (tig-hub docs/API.md, "Git") */
  if (agent_line_after(output, AGENT_HUB_PREFIX "reject ", reason, reason_size)) {
    agent_log_error("push to %s was rejected, so pushing there is paused until it is resolved: %s", label, reason);
    return AGENT_PUSH_REJECTED;
  }
  if (agent_line_after(output, AGENT_HUB_PREFIX "error ", reason, reason_size)) {
    agent_log_warning("%s could not check the push, which will be retried: %s", label, reason);
    return AGENT_PUSH_FAILED;
  }
  if (agent_push_was_rejected(output)) {
    agent_rejection(output, reason, reason_size);
    agent_log_error("push to %s was rejected, so pushing there is paused until it is resolved "
                    "(history is never force-pushed): %s",
                    label, output);
    return AGENT_PUSH_REJECTED;
  }
  agent_last_line(output, reason, reason_size);
  agent_log_warning("push to %s failed and will be retried: %s", label, output);
  return AGENT_PUSH_FAILED;
}

/* pushes to the configured remote over SSH, with the deploy key */
agent_push_result agent_push(const agent_config *config, char *reason, size_t reason_size) {
  char repository_path[AGENT_PATH_MAX];
  char key_path[AGENT_PATH_MAX];
  char known_hosts_path[AGENT_PATH_MAX];
  char ssh_command[3 * AGENT_PATH_MAX];
  int written;

  reason[0] = '\0';
  if (config->remote[0] == '\0') {
    /* a remote taken out of the configuration is taken out of the repository too */
    agent_configure_remote(config);
    return AGENT_PUSH_SKIPPED;
  }

  if (agent_path(repository_path, sizeof(repository_path), config, "repository") != 0 ||
      agent_path(key_path, sizeof(key_path), config, "keys/deploy_ed25519") != 0 ||
      agent_path(known_hosts_path, sizeof(known_hosts_path), config, "keys/known_hosts") != 0 ||
      agent_configure_remote(config) != 0) {
    return AGENT_PUSH_FAILED;
  }

  /* the host's key is trusted on first use and pinned in known_hosts afterwards */
  written = snprintf(ssh_command, sizeof(ssh_command),
                     "GIT_SSH_COMMAND=ssh -i '%s' -o IdentitiesOnly=yes -o BatchMode=yes -o ConnectTimeout=30 "
                     "-o StrictHostKeyChecking=accept-new -o UserKnownHostsFile='%s'",
                     key_path, known_hosts_path);
  if (written < 0 || (size_t)written >= sizeof(ssh_command)) {
    agent_log_error("ssh command too long");
    return AGENT_PUSH_FAILED;
  }

  {
    const char *env[] = {"GIT_TERMINAL_PROMPT=0", ssh_command, 0};

    return agent_git_push(repository_path, "origin", config->remote, env, reason, reason_size);
  }
}
