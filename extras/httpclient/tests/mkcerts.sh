#!/bin/sh
# mkcerts.sh DIR - a private test CA and server certificates for the wget/curl tests.
#   ca.crt                 the test root CA (what --cacert / --ca-certificate is given)
#   good       leaf for good.test, qemu-host, localhost, alias.test; root -> intermediate -> leaf
#   ec         the same names, P-256 key (ECDSA), signed by the intermediate
#   expired    good.test etc., valid 2020-01-01 .. 2021-01-01
#   future     good.test etc., valid from 2099-01-01
#   wronghost  only other.test
#   untrusted  good.test etc., from a second CA that is not in ca.crt
# Each NAME has NAME.key and NAME.chain.pem (leaf + intermediates) for the server.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
D=$1
mkdir -p "$D" && cd "$D"
SAN="subjectAltName=DNS:good.test,DNS:qemu-host,DNS:localhost,DNS:alias.test"
cat > ca.cnf <<'EOF'
[ ca ]
default_ca = d
[ d ]
dir = .
database = index.txt
new_certs_dir = .
serial = serial
default_md = sha256
policy = p
copy_extensions = none
unique_subject = no
[ p ]
commonName = supplied
[ leaf ]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:good.test,DNS:qemu-host,DNS:localhost,DNS:alias.test
EOF
: > index.txt
echo 1000 > serial
q() { "$@" >/dev/null 2>&1 || { echo "mkcerts: failed: $*" >&2; "$@"; exit 1; }; }
root() {   # NAME CN
    q openssl req -x509 -newkey rsa:2048 -nodes -keyout "$1.key" -out "$1.crt" -days 3650 -subj "/CN=$2" \
        -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign"
}
leaf() {   # NAME CN CA_NAME SAN [KEYOPTS...]
    n=$1 cn=$2 ca=$3 san=$4
    shift 4
    q openssl req -new -newkey "$@" -nodes -keyout "$n.key" -out "$n.csr" -subj "/CN=$cn"
    printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n%s\n' "$san" > "$n.ext"
    q openssl x509 -req -in "$n.csr" -CA "$ca.crt" -CAkey "$ca.key" -CAcreateserial -days 825 -sha256 \
        -extfile "$n.ext" -out "$n.crt"
}
root ca "kern36 test root CA"
root evilca "untrusted test CA"
# intermediate CA signed by the root
q openssl req -new -newkey rsa:2048 -nodes -keyout inter.key -out inter.csr -subj "/CN=kern36 test intermediate CA"
printf 'basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign,cRLSign\n' > inter.ext
q openssl x509 -req -in inter.csr -CA ca.crt -CAkey ca.key -CAcreateserial -days 3650 -sha256 -extfile inter.ext -out inter.crt

leaf good good.test inter "$SAN" rsa:2048
leaf ec good.test inter "$SAN" ec -pkeyopt ec_paramgen_curve:P-256
leaf wronghost other.test ca "subjectAltName=DNS:other.test" rsa:2048
leaf untrusted good.test evilca "$SAN" rsa:2048
cat good.crt inter.crt > good.chain.pem
cat ec.crt inter.crt > ec.chain.pem
cp wronghost.crt wronghost.chain.pem
cp untrusted.crt untrusted.chain.pem
for n in expired future; do      # openssl 3.0's x509 cannot set dates: use "openssl ca"
    q openssl req -new -newkey rsa:2048 -nodes -keyout $n.key -out $n.csr -subj "/CN=good.test"
done
q openssl ca -config ca.cnf -batch -notext -cert ca.crt -keyfile ca.key -extensions leaf \
    -startdate 20200101000000Z -enddate 20210101000000Z -in expired.csr -out expired.crt
q openssl ca -config ca.cnf -batch -notext -cert ca.crt -keyfile ca.key -extensions leaf \
    -startdate 20990101000000Z -enddate 20991231000000Z -in future.csr -out future.crt
cp expired.crt expired.chain.pem
cp future.crt future.chain.pem
# a CA file with the test root among other certificates (the Mozilla bundle + ours)
cat "$HERE/../ca-bundle.pem" ca.crt > bundle-plus-test.pem
echo "mkcerts: done in $D"
