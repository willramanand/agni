#!/usr/bin/env bash
# Disposable loopback-only compose service. The image runs init scripts after
# initdb, so files copied here exist before the normal server enables TLS.
(
    set -euo pipefail
    install -m 600 /certs-src/server.key "$PGDATA/server.key"
    install -m 644 /certs-src/server.crt "$PGDATA/server.crt"
    echo 'ssl = on' >> "$PGDATA/postgresql.conf"

    # Match the four fixture roles before the image's general host rule.
    {
        cat <<'EOF'
host crux crux_trust all trust
host crux crux_pw    all password
host crux crux_md5   all md5
host crux crux_scram all scram-sha-256
EOF
        cat "$PGDATA/pg_hba.conf"
    } > "$PGDATA/pg_hba.test"
    mv "$PGDATA/pg_hba.test" "$PGDATA/pg_hba.conf"

    psql -v ON_ERROR_STOP=1 --username "$POSTGRES_USER" --dbname "$POSTGRES_DB" <<'EOSQL'
CREATE USER crux_trust;
SET password_encryption = 'scram-sha-256';
CREATE USER crux_scram PASSWORD 'crux_test_pw_1';
CREATE USER crux_pw PASSWORD 'crux_test_pw_1';
SET password_encryption = 'md5';
CREATE USER crux_md5 PASSWORD 'crux_test_pw_1';
EOSQL
)
