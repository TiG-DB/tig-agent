#!/bin/sh
# Runs the agent against a fake TiG hub and a plain Git remote at once: linking, the whole history going to the hub,
# pushing to both, each one rejecting or failing without holding up the other, a hub whose clock is out, a key removed
# from the account and linked again, and unlinking.
set -eu

agent=$1
here=$(cd "$(dirname "$0")" && pwd)
command -v python3 >/dev/null 2>&1 || { echo "skipped: no python3"; exit 77; }

work=$(mktemp -d)
server=
trap '[ -z "$server" ] || kill "$server" 2>/dev/null; rm -rf "$work"' EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

hub=$work/hub
mkdir "$hub"
python3 "$here/fake_hub.py" "$work/port" "$hub" &
server=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do [ -s "$work/port" ] && break; sleep 0.5; done
[ -s "$work/port" ] || fail "the fake hub did not start"
url=http://127.0.0.1:$(cat "$work/port")

git init -q --bare "$work/remote.git"
cat >"$work/agent.conf" <<CONF
data_dir = $work/data
remote = $work/remote.git
CONF
run() { "$agent" --config "$work/agent.conf" "$@"; }
repository=$work/data/repository
head() { git -C "$1" rev-parse "$2"; }
entity() { cut -d' ' -f1 "$hub/entities" | tail -1; }
hub_repo() { echo "$hub/repos/$(entity).git"; }
mode() { printf '%s\n' "$1" >"$hub/git-mode"; }

# before linking, status says how; the plain remote works as before
run init >/dev/null
run collect
run push
run status | grep -q '^hub *(not linked: see tig-agent link)$' || fail "status does not say the hub is not linked"
[ ! -e "$hub/entities" ] || fail "the hub was asked for something before linking"

# a bad address is refused before anything is sent
status=0
run link ftp://example.com 2>"$work/bad-url.err" || status=$?
[ "$status" -eq 2 ] || fail "expected exit status 2 for a bad hub address, got $status"
grep -q 'not a hub' "$work/bad-url.err" || fail "a bad hub address was not explained"

# refusing on the hub links nothing
printf 'deny\n' >"$hub/decision"
status=0
run link "$url" >"$work/deny.out" 2>"$work/deny.err" || status=$?
[ "$status" -eq 1 ] || fail "expected exit status 1 for a refused link, got $status"
grep -q 'refused' "$work/deny.err" || fail "a refused link was not reported"
[ ! -e "$work/data/hub/link" ] || fail "a refused link was saved"

# Approval enrols the key even if the hub then refuses to create an entity.
printf 'approve\n' >"$hub/decision"
fingerprint=$(ssh-keygen -l -E sha256 -f "$work/data/keys/device_ed25519.pub" | cut -d' ' -f2)
printf '/api/v1/entities\n' >"$hub/rate-limit"
status=0
run link "$url" >"$work/limited.out" 2>"$work/limited.err" || status=$?
[ "$status" -eq 1 ] && grep -q '429' "$work/limited.err" || fail "expected entity creation to be rate limited"
grep -q "^$fingerprint " "$hub/enrolled" || fail "approval did not enrol the key"
run status | grep -q '^hub .*pending' || fail "status did not show the pending link"
run push
[ ! -e "$hub/auth.log" ] || fail "a pending link attempted a Git push"
run unlink >"$work/cancel.out"
grep -q "^$fingerprint " "$hub/enrolled" && fail "cancelling a pending link left the key enrolled"
[ ! -e "$work/data/hub/link" ] || fail "cancelling a pending link left the link"
rm "$hub/rate-limit"

# Pause origin, then make it writable again. Only a manual push should resume it.
before=$(head "$work/remote.git" main)
hook=$work/remote.git/hooks/pre-receive
printf '#!/bin/sh\nexit 1\n' >"$hook"
chmod +x "$hook"
sleep 1
run collect
status=0
run push 2>"$work/paused.err" || status=$?
[ "$status" -eq 3 ] || fail "expected a rejection from origin before linking"
rm "$hook"

# linking shows where to approve it, makes the repository and pushes the whole history there
run link "$url/" >"$work/link.out" 2>"$work/link.err" || { cat "$work/link.out" "$work/link.err"; fail "link failed"; }
grep -q "^  $url/link?code=[B-Z]\{4\}-[B-Z]\{4\}$" "$work/link.out" || fail "link did not show where to approve it"
grep -q 'shows the code [B-Z]\{4\}-[B-Z]\{4\}\.' "$work/link.out" || fail "link did not show the code"
grep -q '^Made the repository ' "$work/link.out" || fail "link did not say it made a repository"
grep -q "^  $url/e/$(entity)$" "$work/link.out" || fail "link did not show the repository's page"
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "the history did not reach the hub"
[ "$(head "$work/remote.git" main)" = "$before" ] || fail "link pushed to a paused remote"
run status | grep -q '^push result *rejected (paused' || fail "link cleared the remote's rejection"
run push
[ "$(head "$work/remote.git" main)" = "$(head "$repository" HEAD)" ] || fail "manual push did not resume the remote"
[ "$(git -C "$(hub_repo)" rev-list --count main)" -eq "$(git -C "$repository" rev-list --count HEAD)" ] ||
  fail "the hub does not have the whole history"
grep -q "|tig-agent [0-9]" "$hub/codes.log" || fail "the hub was not told which client asked"
[ "$(cut -d'|' -f1 "$hub/codes.log" | tail -1)" = "$(uname -n | cut -d. -f1)" ] || fail "the label is not the machine's name"
grep -q ' tig-agent/[0-9]' "$hub/requests.log" || fail "requests did not say which agent made them"
grep -q "^$fingerprint " "$hub/enrolled" || fail "the signing key was not enrolled"

# the token goes with each Git request, and is never kept in the repository's configuration
grep -qx none "$hub/auth.log" && fail "a Git request went without a token"
grep -qx Basic "$hub/auth.log" || fail "Git did not send the token"
git -C "$repository" config --local --name-only --get-regexp '^http\.' && fail "the repository's configuration holds an http setting"
grep -q 'v4\.public' "$repository/.git/config" && fail "the token was written to the repository's configuration"
[ "$(git -C "$repository" remote get-url hub)" = "$url/git/$(entity).git" ] || fail "the hub remote is not set"

run status >"$work/status.out"
grep -q "^hub *$url/e/$(entity)$" "$work/status.out" || fail "status does not show the hub"
grep -q '^hub result *ok$' "$work/status.out" || fail "status does not show the hub push"
grep -q '^push result *ok$' "$work/status.out" || fail "status does not show the remote push"
grep -q "^remote *$work/remote.git$" "$work/status.out" || fail "status does not show the remote"

# linking again while linked changes nothing
run link "$url" >"$work/again.out"
grep -q 'already linked' "$work/again.out" || fail "linking again did not say it is already linked"
[ "$(wc -l <"$hub/entities" | tr -d ' ')" -eq 1 ] || fail "linking again made another repository"

# another hub is refused while this one is linked
status=0
run link http://127.0.0.1:9 2>"$work/other.err" || status=$?
[ "$status" -eq 1 ] || fail "linking to a second hub did not fail"
grep -q 'unlink first' "$work/other.err" || fail "linking to a second hub did not say to unlink first"

# later commits go to both
sleep 1
run collect
run push
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "the hub is not at HEAD"
[ "$(head "$work/remote.git" main)" = "$(head "$repository" HEAD)" ] || fail "the remote is not at HEAD"

# the hub rejects a push: pushing there pauses with its reason, and the remote carries on
mode reject
before=$(head "$(hub_repo)" main)
sleep 1
run collect
status=0
run push 2>"$work/reject.err" || status=$?
[ "$status" -eq 3 ] || fail "expected exit status 3 for a push the hub rejected, got $status"
[ "$(head "$(hub_repo)" main)" = "$before" ] || fail "the hub took a push it rejected"
[ "$(head "$work/remote.git" main)" = "$(head "$repository" HEAD)" ] || fail "the remote was held up by the hub"
run status >"$work/status.out"
grep -q '^hub result *rejected (paused' "$work/status.out" || fail "status does not show the hub paused"
grep -q '^hub reason *unsigned [0-9a-f]* key SHA256:unknown is not in .tig/allowed_signers$' "$work/status.out" ||
  { cat "$work/status.out"; cat "$work/reject.err"; fail "status does not show why the hub rejected the push"; }
grep -q '^push result *ok$' "$work/status.out" || fail "the remote's result changed"

# once resolved, a manual push resumes it
mode ok
run push
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "the hub did not resume"
run status | grep -q '^hub reason' && fail "the reason stayed after a good push"

# a hub that can't check the push, or is busy, is retried, not paused
for failure in error busy; do
  mode $failure
  sleep 1
  run collect
  status=0
  run push 2>"$work/$failure.err" || status=$?
  [ "$status" -eq 1 ] || fail "expected exit status 1 when the hub is $failure, got $status"
  run status | grep -q '^hub result *failed$' || fail "status does not show a failed push when the hub is $failure"
done
run status | grep -q '^hub reason *.*503' || fail "status does not show the hub was busy"
mode ok
run push
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "the hub did not catch up"

# the remote rejects a push: it pauses, and the hub carries on
git clone -q -b main "$work/remote.git" "$work/other"
git -C "$work/other" -c user.name=Other -c user.email=other@example.com commit -q --allow-empty -m "Diverge"
git -C "$work/other" push -q origin HEAD:main
sleep 1
run collect
status=0
run push 2>/dev/null || status=$?
[ "$status" -eq 3 ] || fail "expected exit status 3 for a push the remote rejected, got $status"
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "the hub was held up by the remote"
run status >"$work/status.out"
grep -q '^push result *rejected (paused' "$work/status.out" || fail "status does not show the remote paused"
grep -q '^push reason *\[rejected\]' "$work/status.out" || fail "status does not show why the remote rejected the push"
grep -q '^hub result *ok$' "$work/status.out" || fail "the hub's result changed"

# leave only the hub, as at the end of a move from another Git host
printf 'data_dir = %s\n' "$work/data" >"$work/agent.conf"
sleep 1
run collect
run push
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "the hub alone is not pushed to"
git -C "$repository" remote get-url origin >/dev/null 2>&1 && fail "origin was left after the remote was removed"
run status >"$work/status.out"
grep -q '^remote *(none)$' "$work/status.out" || fail "status does not show there is no remote"
grep -q '^deploy key' "$work/status.out" && fail "status shows a deploy key that nothing uses"

# the hub is ahead of the device's clock: it says so, and the agent asks again with the hub's time
printf '3600\n' >"$hub/offset"
sleep 1
run collect
run push 2>"$work/skew.err"
grep -q 'asking again with its time' "$work/skew.err" || fail "a clock that is out was not corrected"
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "a device with a clock that is out did not push"
rm "$hub/offset"

# the key is removed from the account: pushing fails and says to link again, which keeps the same repository
grep -v "^$fingerprint " "$hub/enrolled" >"$hub/enrolled.new" || true
mv "$hub/enrolled.new" "$hub/enrolled"
sleep 1
run collect
status=0
run push 2>/dev/null || status=$?
[ "$status" -eq 1 ] || fail "expected exit status 1 for a key no longer on the account, got $status"
run status | grep -q '^hub reason *.*run tig-agent link' || fail "status does not say to link again"
before=$(entity)
# A pending re-enrolment still knows the old entity, but must not push until it is confirmed.
printf '/api/v1/entities/%s\n' "$before" >"$hub/rate-limit"
status=0
run link "$url" >"$work/check.out" 2>"$work/check.err" || status=$?
[ "$status" -eq 1 ] && grep -q '429' "$work/check.err" || fail "expected the entity check to be rate limited"
rm "$hub/rate-limit"
requests=$(wc -l <"$hub/requests.log")
run push
[ "$(wc -l <"$hub/requests.log")" = "$requests" ] || fail "push contacted the hub during pending re-enrolment"
run link "$url" >"$work/relink.out" 2>/dev/null || fail "linking again failed"
grep -q 'as before' "$work/relink.out" || fail "linking again did not keep the repository"
[ "$(entity)" = "$before" ] && [ "$(wc -l <"$hub/entities" | tr -d ' ')" -eq 1 ] || fail "linking again made another repository"
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "linking again did not push"

# unlinking takes the key off the account and stops pushing there; the repository stays on the hub
run unlink >"$work/unlink.out"
grep -q "^  $url/e/$before$" "$work/unlink.out" || fail "unlink did not say where the repository is"
grep -q "^$fingerprint " "$hub/enrolled" && fail "unlink left the key on the account"
[ ! -e "$work/data/hub/link" ] || fail "unlink left the link"
git -C "$repository" remote get-url hub >/dev/null 2>&1 && fail "unlink left the hub remote"
run status | grep -q '^hub *(not linked' || fail "status still shows a hub after unlinking"
before=$(head "$(hub_repo)" main)
sleep 1
run collect
run push
[ "$(head "$(hub_repo)" main)" = "$before" ] || fail "the agent pushed to the hub after unlinking"
run unlink | grep -q 'not linked' || fail "unlinking twice did not say it is not linked"

# A failure on the first API token can be resumed without another device code.
printf '/api/v1/token\n' >"$hub/rate-limit"
status=0
run link "$url" >"$work/token.out" 2>"$work/token.err" || status=$?
[ "$status" -eq 1 ] && grep -q '429' "$work/token.err" || fail "expected the API token to be rate limited"
rm "$hub/rate-limit"
codes=$(wc -l <"$hub/codes.log")
run link >"$work/resume.out" || fail "could not resume the pending link"
[ "$(wc -l <"$hub/codes.log")" = "$codes" ] || fail "resuming the link required approval again"
[ "$(head "$(hub_repo)" main)" = "$(head "$repository" HEAD)" ] || fail "resuming did not push the history"
run unlink >/dev/null

# no request files are left behind
[ -z "$(ls "$work/data/hub")" ] || fail "files were left in the hub directory: $(ls "$work/data/hub")"

echo "end to end hub: ok"
