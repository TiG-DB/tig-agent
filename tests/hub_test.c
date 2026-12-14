/* The parts of the hub client that need no hub: IDs, and the token as Git sends it. end_to_end_hub.sh runs the rest
   against a fake hub. */
#include "agent.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #condition); \
      ++failures;                                                           \
    }                                                                       \
  } while (0)

static int failures;

static void test_ids(void) {
  CHECK(agent_hub_id_ok("e_01JF3Q4W8X2Y9Z7A6B5C4D3E2F", "e_"));
  CHECK(agent_hub_id_ok("a_01JF3Q4W8X2Y9Z7A6B5C4D3E2F", "a_"));
  CHECK(!agent_hub_id_ok("a_01JF3Q4W8X2Y9Z7A6B5C4D3E2F", "e_"));
  CHECK(!agent_hub_id_ok("e_01JF3Q4W8X2Y9Z7A6B5C4D3E2", "e_"));   /* too short */
  CHECK(!agent_hub_id_ok("e_01JF3Q4W8X2Y9Z7A6B5C4D3E2FF", "e_")); /* too long */
  CHECK(!agent_hub_id_ok("e_01JF3Q4W8X2Y9Z7A6B5C4D3E2I", "e_"));  /* I is not Crockford base32 */
  CHECK(!agent_hub_id_ok("e_01jf3q4w8x2y9z7a6b5c4d3e2f", "e_"));  /* the hub's IDs are upper case */
  CHECK(!agent_hub_id_ok("e_../../../../../../../etc/x", "e_"));
  CHECK(!agent_hub_id_ok("", "e_"));
}

static void test_basic_auth(void) {
  char out[64];

  CHECK(agent_hub_basic_auth("abc", out, sizeof(out)) == 0);
  CHECK(strcmp(out, "Basic dGlnOmFiYw==") == 0);
  CHECK(agent_hub_basic_auth("abcd", out, sizeof(out)) == 0);
  CHECK(strcmp(out, "Basic dGlnOmFiY2Q=") == 0);
  CHECK(agent_hub_basic_auth("abcde", out, sizeof(out)) == 0);
  CHECK(strcmp(out, "Basic dGlnOmFiY2Rl") == 0);
  CHECK(agent_hub_basic_auth("v4.public.eyJhIjoxfQ", out, sizeof(out)) == 0);
  CHECK(strcmp(out, "Basic dGlnOnY0LnB1YmxpYy5leUpoSWpveGZR") == 0);
  /* too small for the answer: refused, not cut short */
  CHECK(agent_hub_basic_auth("abcdef", out, 10) != 0);
}

static void test_urls(void) {
  agent_hub_link link;
  char out[128];

  memset(&link, 0, sizeof(link));
  strcpy(link.url, "https://hub.example.com");
  strcpy(link.entity, "e_01JF3Q4W8X2Y9Z7A6B5C4D3E2F");
  CHECK(agent_hub_git_url(&link, out, sizeof(out)) == 0);
  CHECK(strcmp(out, "https://hub.example.com/git/e_01JF3Q4W8X2Y9Z7A6B5C4D3E2F.git") == 0);
  CHECK(agent_hub_page_url(&link, out, sizeof(out)) == 0);
  CHECK(strcmp(out, "https://hub.example.com/e/e_01JF3Q4W8X2Y9Z7A6B5C4D3E2F") == 0);
  CHECK(agent_hub_git_url(&link, out, 20) != 0);
}

int main(void) {
  test_ids();
  test_basic_auth();
  test_urls();
  return failures == 0 ? 0 : 1;
}
