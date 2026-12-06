#!/bin/sh
# tools/pkg/k36upload.sh - transfer a kern36 package repository to and from the web host,
# with lftp (docs/updates.md; used by .github/workflows/packages.yml).
#
#   k36upload.sh fetch REMOTE_DIR LOCAL_DIR   download the published INDEX and *.k36pkg
#                                             (creates REMOTE_DIR when it does not exist yet)
#   k36upload.sh publish OUT REMOTE_DIR       upload what k36publish.py assemble chose
#                                             (OUT/.publish/upload.txt, in order: packages first,
#                                             INDEX.sig and INDEX last, each written under a
#                                             temporary name and renamed), then delete the
#                                             files of OUT/.publish/delete.txt
#   k36upload.sh put FILE REMOTE_DIR          one file (a release image), same renaming
#
# Configuration (GitHub repository variables, and secrets for the credentials):
#   K36_UPLOAD_METHOD     sftp | ftps (explicit TLS, "FTP with AUTH TLS") | ftps-implicit
#                         (port 990) | ftp (no encryption: the password crosses the internet
#                         in the clear) | file (local directory, tests only)
#   K36_UPLOAD_HOST       the server name, e.g. ftp.samirtalegaon.com
#   K36_UPLOAD_PORT       optional (default: 22 sftp, 21 ftp/ftps, 990 ftps-implicit)
#   K36_UPLOAD_USER       the account name
#   K36_UPLOAD_PASSWORD   secret: the account's password (sftp: unless a key is given)
#   K36_UPLOAD_SSH_KEY    secret, sftp only: a private key (OpenSSH format) instead
#   K36_SFTP_KNOWN_HOSTS  sftp only, required: the server's public host key line(s), as
#                         `ssh-keyscan -p PORT HOST` prints them (checked against the
#                         fingerprint the hosting company shows); the connection is refused
#                         if the server presents another key
#   K36_FTPS_VERIFY       ftps: "no" skips the TLS certificate check (shared hosts often
#                         present a certificate for their own server name; better: use that
#                         name as K36_UPLOAD_HOST)
#   K36_FTPS_DATA         ftps: "clear" encrypts the login (user name, password, commands)
#                         but sends the files themselves unencrypted. For servers on which
#                         encrypted file transfers fail now and then ("max-retries exceeded").
#                         The files are public and signed, so nothing secret is exposed.
#   K36_UPLOAD_DEBUG      any value: print lftp's conversation with the server (the password
#                         is not printed)
set -eu
die() { echo "k36upload: $*" >&2; exit 1; }
command -v lftp >/dev/null || die "lftp is not installed (sudo apt-get install lftp)"
METHOD=${K36_UPLOAD_METHOD:-}
HOST=${K36_UPLOAD_HOST:-}
USER_=${K36_UPLOAD_USER:-}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
chmod 700 "$TMP"
SETS="set cmd:fail-exit yes; set net:max-retries 6; set net:timeout 60; set net:reconnect-interval-base 10; set net:reconnect-interval-multiplier 1.5;"
[ -z "${K36_UPLOAD_DEBUG:-}" ] || SETS="debug 3; $SETS"

case $METHOD in
sftp)
    [ -n "${K36_SFTP_KNOWN_HOSTS:-}" ] || die "K36_SFTP_KNOWN_HOSTS is not set: run 'ssh-keyscan -p ${K36_UPLOAD_PORT:-22} $HOST', compare the fingerprint with the one your host shows, and store the output in that repository variable (docs/updates.md)"
    printf '%s\n' "$K36_SFTP_KNOWN_HOSTS" > "$TMP/known_hosts"
    SSH="ssh -a -x -o UserKnownHostsFile=$TMP/known_hosts -o StrictHostKeyChecking=yes -o GlobalKnownHostsFile=/dev/null"
    if [ -n "${K36_UPLOAD_SSH_KEY:-}" ]; then
        printf '%s\n' "$K36_UPLOAD_SSH_KEY" > "$TMP/id"; chmod 600 "$TMP/id"
        SSH="$SSH -o IdentitiesOnly=yes -o BatchMode=yes -i $TMP/id"
        export LFTP_PASSWORD=dummy                 # lftp wants one; ssh uses the key
    else
        [ -n "${K36_UPLOAD_PASSWORD:-}" ] || die "sftp needs K36_UPLOAD_PASSWORD or K36_UPLOAD_SSH_KEY"
        export LFTP_PASSWORD="$K36_UPLOAD_PASSWORD"
    fi
    SETS="$SETS set sftp:connect-program \"$SSH\"; set sftp:auto-confirm no;"
    URL="sftp://$HOST:${K36_UPLOAD_PORT:-22}";;
ftps|ftps-implicit|ftp)
    [ -n "${K36_UPLOAD_PASSWORD:-}" ] || die "$METHOD needs K36_UPLOAD_PASSWORD"
    export LFTP_PASSWORD="$K36_UPLOAD_PASSWORD"
    SETS="$SETS set ftp:passive-mode yes;"
    if [ "$METHOD" = ftp ]; then
        echo "k36upload: WARNING: plain FTP sends the password unencrypted; use sftp or ftps if the host offers it" >&2
        SETS="$SETS set ftp:ssl-allow no;"; URL="ftp://$HOST:${K36_UPLOAD_PORT:-21}"
    else
        V=yes; [ "${K36_FTPS_VERIFY:-yes}" = no ] && { V=no; echo "k36upload: WARNING: TLS certificate not verified (K36_FTPS_VERIFY=no)" >&2; }
        P=yes; [ "${K36_FTPS_DATA:-}" = clear ] && { P=no; echo "k36upload: NOTE: files are sent unencrypted (K36_FTPS_DATA=clear); the login is still encrypted" >&2; }
        SETS="$SETS set ftp:ssl-force yes; set ftp:ssl-protect-data $P; set ftp:ssl-protect-list $P; set ssl:verify-certificate $V;"
        if [ "$METHOD" = ftps ]; then URL="ftp://$HOST:${K36_UPLOAD_PORT:-21}"; else URL="ftps://$HOST:${K36_UPLOAD_PORT:-990}"; fi
    fi;;
file)
    URL="file:///";;
*)
    die "K36_UPLOAD_METHOD must be sftp, ftps, ftps-implicit or ftp (it is '${METHOD}')";;
esac
if [ "$METHOD" != file ] && { [ -z "$HOST" ] || [ -z "$USER_" ]; }; then die "K36_UPLOAD_HOST and K36_UPLOAD_USER must be set"; fi

# lftp's own quoting: a path may not contain a quote or a newline
q() { case $1 in *[\"\'\\]*|*"
"*) die "unsupported character in '$1'";; esac; printf '"%s"' "$1"; }

run_lftp() {    # the command file $TMP/cmds
    if [ "$METHOD" = file ]; then OPEN="open $URL"; else OPEN="open --env-password -u $(q "$USER_") $URL"; fi
    { echo "$SETS"; echo "$OPEN"; cat "$TMP/cmds"; echo "bye"; } > "$TMP/script"
    lftp -f "$TMP/script"
}

cmd=${1:-}
case $cmd in
fetch)
    [ $# = 3 ] || die "usage: k36upload.sh fetch REMOTE_DIR LOCAL_DIR"
    mkdir -p "$3"
    { echo "mkdir -p -f $(q "$2")"; echo "cd $(q "$2")"
      echo "mirror --no-perms --no-recursion -I INDEX -I \"*.k36pkg\" . $(q "$(cd "$3" && pwd)")"; } > "$TMP/cmds"
    run_lftp
    echo "k36upload: fetched $(ls "$3" | grep -c '\.k36pkg$' || true) package files and $( [ -f "$3/INDEX" ] && echo an || echo no) INDEX from $2";;
publish|put)
    if [ "$cmd" = publish ]; then
        [ $# = 3 ] || die "usage: k36upload.sh publish OUT REMOTE_DIR"
        OUT=$(cd "$2" && pwd); LIST="$OUT/.publish/upload.txt"; DEL="$OUT/.publish/delete.txt"
    else
        [ $# = 3 ] && [ -f "$2" ] || die "usage: k36upload.sh put FILE REMOTE_DIR"
        OUT=$(cd "$(dirname "$2")" && pwd); basename "$2" > "$TMP/one"; LIST="$TMP/one"; DEL=/dev/null
    fi
    { echo "mkdir -p -f $(q "$3")"; echo "cd $(q "$3")"
      while read -r f; do
          [ -n "$f" ] || continue
          echo "put $(q "$OUT/$f") -o $(q "$f.part")"
          echo "rm -f $(q "$f")"
          echo "mv $(q "$f.part") $(q "$f")"
      done < "$LIST"
      while read -r f; do [ -n "$f" ] && echo "rm -f $(q "$f")"; done < "$DEL"; } > "$TMP/cmds"
    run_lftp
    echo "k36upload: uploaded $(grep -c . "$LIST") files to $3, deleted $(grep -c . "$DEL" || true)";;
*)
    die "usage: k36upload.sh fetch|publish|put ... (see the top of this file)";;
esac
