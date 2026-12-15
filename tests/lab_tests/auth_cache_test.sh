#!/usr/bin/env bash
# Run after the lab's PostgreSQL migration, before owprov connects to the template DB.
set -euo pipefail

pg=${PG_CONTAINER:-postgres}
db=auth_cache_$$
certs=/tmp/owprov-data/certs
work=$(mktemp -d)
containers=()
db_created=false
cleanup() {
    local status=$?
    if (( status != 0 )); then
        for container in "${containers[@]}"; do docker logs --tail 30 "$container" >&2 || true; done
    fi
    if (( ${#containers[@]} )); then docker rm -fv "${containers[@]}" >/dev/null; fi
    if "$db_created"; then docker exec "$pg" dropdb -U owprov "$db"; fi
    rm -r "$work"
}
trap cleanup EXIT

sql() { docker exec "$pg" psql -XqAt -v ON_ERROR_STOP=1 -U owprov -d "$db" -c "$1"; }
redis() { docker exec "$redis_id" redis-cli --raw -e "$@"; }
wait_for_redis() {
    local i
    for ((i=0; i<30; i++)); do
        if [[ $(redis PING 2>/dev/null) == PONG ]]; then return 0; fi
        sleep 1
    done
    echo 'Redis did not become ready' >&2
    return 1
}
expect() {
    if [[ $1 != "$2" ]]; then
        echo "FAIL at line ${BASH_LINENO[0]}: expected '$1', got '$2'" >&2
        exit 1
    fi
}

docker exec "$pg" createdb -U owprov -T owprov "$db"
db_created=true
# Keep the endpoint across the restart and start recovery with an empty cache.
redis_port=16379
redis_id=$(docker run -d -p "127.0.0.1:$redis_port:6379" redis:7-alpine redis-server --save "")
containers+=("$redis_id")
wait_for_redis
# Both replicas discover the same lab mock_owsec without joining the Kafka consumer group.
redis SET service-registry:owsec:lab \
    "{\"instanceId\":\"lab\",\"type\":\"owsec\",\"privateEndPoint\":\"https://localhost:16001\",\"publicEndPoint\":\"https://localhost:16001\",\"accessKey\":\"testkey\",\"lastUpdate\":$(date +%s)}" >/dev/null

sed 's/^alb.enable = true$/alb.enable = false/' owprov.properties.tmpl > "$work/owprov.tmpl"
writer=18005
reader=18006
user=00000000-0000-0000-0000-000000000003
co_owner=00000000-0000-0000-0000-000000000004
co_owner_token=user-admin-operator-b-token
for port in "$writer" "$reader"; do
    id=$(docker run -d --network host \
        -v "$certs:/owprov-data/certs:ro" \
        -v "$certs/restapi-ca.pem:/usr/local/share/ca-certificates/restapi-ca-selfsigned.crt:ro" \
        -v "$work/owprov.tmpl:/owprov.properties.tmpl:ro" \
        -e TEMPLATE_CONFIG=true -e SELFSIGNED_CERTS=true -e KAFKA_ENABLE=false \
        -e STORAGE_TYPE=postgresql -e STORAGE_TYPE_POSTGRESQL_DATABASE="$db" \
        -e STORAGE_TYPE_POSTGRESQL_PORT="${PGPORT:-5432}" \
        -e REDIS_HOST=127.0.0.1 -e REDIS_PORT="$redis_port" -e REDIS_CACHE_TTL=60 \
        -e RESTAPI_HOST_PORT="$port" -e SYSTEM_URI_PUBLIC="https://localhost:$port" \
        -e INTERNAL_RESTAPI_HOST_PORT="$((port+1000))" -e SYSTEM_URI_PRIVATE="https://localhost:$((port+1000))" \
        "${OWPROV_IMAGE:-owprov:test}")
    containers+=("$id")
    ready_url="https://localhost:$port/api/v1/venue"
    for ((i=0; i<40; i++)); do
        if curl -kfs --max-time 2 -H 'Authorization: Bearer root-test-token' "$ready_url" >/dev/null; then break; fi
        sleep 1
    done
    curl -kfSs --max-time 3 -H 'Authorization: Bearer root-test-token' "$ready_url" >/dev/null
done

venues() {
    local status
    status=$(curl -ksS --max-time 10 -H "Authorization: Bearer ${2:-user-admin-token}" \
        -o "$work/response" -w '%{http_code}' "https://localhost:$1/api/v1/venue")
    case $status in
        200) jq -ce '[.venues[].id] | sort' "$work/response" ;;
        403) echo forbidden ;;
        *) cat "$work/response" >&2; return 1 ;;
    esac
}
mutate() {
    local status
    status=$(curl -ksS --max-time 10 -o "$work/response" -w '%{http_code}' -X "$1" \
        -H 'Authorization: Bearer root-test-token' -H 'Content-Type: application/json' \
        -d "$3" "https://localhost:$writer/api/$2")
    if [[ $status != "$4" ]]; then cat "$work/response" >&2; expect "$4" "$status"; fi
}

role_key="auth-cache:rbac-user:$user"
co_owner_key="auth-cache:rbac-user:$co_owner"
policy_key=auth-cache:rbac-policy:allow
grant='[{"resources":["venue"],"access":["READ"]}]'
sql "INSERT INTO entities (id,name,parent) VALUES ('entity','Entity','0000-0000-0000');
     INSERT INTO venues (id,name,entity) VALUES ('a','A','entity'), ('b','B','entity');
     INSERT INTO policies (id,name,entries) VALUES ('allow','Allow','$grant'), ('deny','Deny','[]');
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy)
     VALUES ('role','Role','[\"$user\",\"$co_owner\"]','entity','a','allow');"

echo 'Cold role and policy reads populate Redis from PostgreSQL'
expect 0 "$(redis EXISTS "$role_key" "$policy_key")"
expect '["a"]' "$(venues "$writer")"
expect 'role' "$(redis GET "$role_key" | jq -er '.roles[0].id')"
expect 'allow' "$(redis GET "$policy_key" | jq -er '.policy.id')"

echo 'A second process uses both shared entries even after the underlying rows change'
sql "UPDATE roles SET venue='b' WHERE id='role'; UPDATE policies SET entries='[]' WHERE id='allow';"
expect '["a"]' "$(venues "$reader")"

echo 'Malformed role JSON and a policy for the wrong ID are repaired from PostgreSQL'
redis SET "$role_key" '{' >/dev/null
redis SET "$policy_key" '{"policy":{"id":"wrong"}}' >/dev/null
expect forbidden "$(venues "$reader")"
expect 'b' "$(redis GET "$role_key" | jq -er '.roles[0].venue')"
expect '{"id":"allow","entries":[]}' "$(redis GET "$policy_key" | jq -ce '.policy | {id,entries}')"

echo 'Rejected and committed mutations preserve or evict only the intended entries'
# Preserve unrelated keys in both namespaces across all mutations.
other_user=auth-cache:rbac-user:unrelated
other_policy=auth-cache:rbac-policy:unrelated
redis MSET "$other_user" '{"roles":[]}' "$other_policy" '{"policy":{"id":"unrelated"}}' >/dev/null
# Fail at COMMIT after the policy UPDATE succeeds.
sql "CREATE FUNCTION reject_policy_commit() RETURNS trigger LANGUAGE plpgsql AS
     'BEGIN RAISE EXCEPTION ''rejected policy commit''; END';
     CREATE CONSTRAINT TRIGGER reject_policy_commit AFTER UPDATE ON policies
     DEFERRABLE INITIALLY DEFERRED FOR EACH ROW WHEN (NEW.name = 'reject')
     EXECUTE FUNCTION reject_policy_commit();"
mutate PUT v1/managementPolicy/allow '{"name":"reject"}' 500
expect Allow "$(sql "SELECT name FROM policies WHERE id='allow'")"
expect 2 "$(redis EXISTS "$policy_key" "$role_key")"
mutate PUT v1/managementPolicy/allow "{\"entries\":$grant}" 200
expect 0 "$(redis EXISTS "$policy_key")"
expect 1 "$(redis EXISTS "$role_key")"
expect '["b"]' "$(venues "$reader")"
mutate PUT v1/managementRole/role '{"managementPolicy":"deny"}' 200
expect 0 "$(redis EXISTS "$role_key")"
expect 1 "$(redis EXISTS "$policy_key")"
expect forbidden "$(venues "$reader")"

echo 'Successful V2 compensation restores PostgreSQL and evicts affected role caches'
# The first scope updates the existing role. The second cannot be inserted.
sql "ALTER TABLE roles ADD CONSTRAINT reject_second_scope CHECK (venue <> 'a');
     CREATE TABLE role_updates (policy text);
     CREATE FUNCTION record_update() RETURNS trigger LANGUAGE plpgsql AS
     'BEGIN INSERT INTO role_updates VALUES (NEW.managementPolicy); RETURN NEW; END';
     CREATE TRIGGER record_update AFTER UPDATE ON roles FOR EACH ROW EXECUTE FUNCTION record_update();"
batch="{\"name\":\"Batch\",\"entity\":\"entity\",\"venueIds\":[\"b\",\"a\"],\"managementPolicy\":\"allow\",\"users\":[\"$user\"]}"
# Older roles can contain more than the single user named in the V2 request.
expect forbidden "$(venues "$reader" "$co_owner_token")"
expect 2 "$(redis EXISTS "$role_key" "$co_owner_key")"
# Failing on the first scope commits nothing and keeps both warm entries.
mutate POST v2/managementRole/0 "$(jq -c '.venueIds = ["a"]' <<< "$batch")" 500
expect 2 "$(redis EXISTS "$role_key" "$co_owner_key")"
mutate POST v2/managementRole/0 "$batch" 500
expect "allow,deny" "$(sql "SELECT string_agg(policy, ',' ORDER BY policy) FROM role_updates")"
expect deny "$(sql "SELECT managementPolicy FROM roles WHERE id='role'")"
expect 0 "$(redis EXISTS "$role_key" "$co_owner_key")"
expect forbidden "$(venues "$reader")"
expect forbidden "$(venues "$reader" "$co_owner_token")"
expect 2 "$(redis EXISTS "$role_key" "$co_owner_key")"

echo 'Failed V2 compensation evicts stale roles and the peer reads the surviving change'
# NOT VALID leaves the existing deny row in place but rejects its restoration.
sql "ALTER TABLE roles ADD CHECK (id <> 'role' OR managementPolicy <> 'deny') NOT VALID;"
mutate POST v2/managementRole/0 "$batch" 500
expect allow "$(sql "SELECT managementPolicy FROM roles WHERE id='role'")"
expect 0 "$(redis EXISTS "$role_key" "$co_owner_key")"
expect 2 "$(redis EXISTS "$other_user" "$other_policy")"
expect '["b"]' "$(venues "$reader")"

echo 'Redis outage falls back to current PostgreSQL roles and policies'
docker stop "$redis_id" >/dev/null
sql "ALTER TABLE roles DROP CONSTRAINT reject_second_scope; UPDATE roles SET venue='a' WHERE id='role';"
expect '["a"]' "$(venues "$reader")"
mutate PUT v1/managementPolicy/allow '{"entries":[]}' 200
expect '[]' "$(sql "SELECT entries FROM policies WHERE id='allow'")"
expect forbidden "$(venues "$reader")"

echo 'Redis recovery repopulates both keys with the current PostgreSQL values'
docker start "$redis_id" >/dev/null
wait_for_redis
redis SET service-registry:owsec:lab \
    "{\"instanceId\":\"lab\",\"type\":\"owsec\",\"privateEndPoint\":\"https://localhost:16001\",\"publicEndPoint\":\"https://localhost:16001\",\"accessKey\":\"testkey\",\"lastUpdate\":$(date +%s)}" >/dev/null
expect 0 "$(redis EXISTS "$role_key" "$policy_key")"
sleep 6  # RedisCache backs off for five seconds after a connection failure.
expect forbidden "$(venues "$reader")"
expect 'a' "$(redis GET "$role_key" | jq -er '.roles[0].venue')"
expect '{"id":"allow","entries":[]}' "$(redis GET "$policy_key" | jq -ce '.policy | {id,entries}')"
