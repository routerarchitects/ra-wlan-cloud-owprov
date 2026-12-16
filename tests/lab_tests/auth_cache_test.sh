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
    exec 3>&- 2>/dev/null || true
    if [[ -n "${pg_pid:-}" ]]; then kill "$pg_pid" >/dev/null 2>&1 || true; wait "$pg_pid" 2>/dev/null || true; fi
    if "$db_created"; then docker exec "$pg" dropdb -f -U owprov "$db"; fi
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
sql "INSERT INTO entities (id,name,parent,venues) VALUES ('entity','Entity','0000-0000-0000','[\"a\",\"b\"]');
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

echo 'Strict RBAC cache validation rejects malformed role/policy payloads and preserves empty venue scope'
for bad_role in \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":\"entity\"}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":\"entity\",\"venue\":null}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":\"entity\",\"venue\":123}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":\"$user\",\"entity\":\"entity\",\"venue\":\"b\"}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\",123],\"entity\":\"entity\",\"venue\":\"b\"}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"venue\":\"b\"}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":null,\"venue\":\"b\"}]}" \
    "{\"roles\":[{\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":\"entity\",\"venue\":\"b\"}]}" \
    "{\"roles\":[{\"id\":\"role\",\"users\":[\"$user\"],\"entity\":\"entity\",\"venue\":\"b\"}]}" \
    "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":\"entity\",\"venue\":\"b\"},{\"id\":\"r2\",\"managementPolicy\":\"allow\",\"users\":[\"$user\"],\"entity\":\"entity\"}]}"
do
    redis SET "$role_key" "$bad_role" >/dev/null
    expect '["b"]' "$(venues "$reader")"
    expect '[{"id":"role","venue":"b"}]' "$(redis GET "$role_key" | jq -ce '[.roles[] | {id,venue}]')"
    ttl=$(redis TTL "$role_key"); [[ $ttl -gt 0 && $ttl -le 60 ]]
done
for bad_pol in \
    '{"policy":{"id":"allow"}}' \
    '{"policy":{"id":"allow","entries":null}}' \
    '{"policy":{"id":"allow","entries":[123]}}' \
    '{"policy":{"id":"allow","entries":[{"access":["READ"]}]}}' \
    '{"policy":{"id":"allow","entries":[{"resources":["venue"]}]}}' \
    '{"policy":{"id":"allow","entries":[{"resources":[123],"access":["READ"]}]}}' \
    '{"policy":{"id":"allow","entries":[{"resources":["venue"],"access":[123]}]}}' \
    '{"policy":{"id":"allow","entries":[{"resources":["venue"],"access":["READ"]},{"resources":["venue"],"access":"READ"}]}}'
do
    redis SET "$policy_key" "$bad_pol" >/dev/null
    expect '["b"]' "$(venues "$reader")"
    expect "{\"id\":\"allow\",\"entries\":$grant}" "$(redis GET "$policy_key" | jq -ce '{id: .policy.id, entries: [.policy.entries[] | {resources, access}]}')"
    ttl=$(redis TTL "$policy_key"); [[ $ttl -gt 0 && $ttl -le 60 ]]
done
redis SET "$role_key" "{\"roles\":[{\"id\":\"role\",\"managementPolicy\":\"allow\",\"users\":[\"$user\",\"$co_owner\"],\"entity\":\"entity\",\"venue\":\"\"}]}" >/dev/null
expect '["a","b"]' "$(venues "$reader")"
redis DEL "$role_key" >/dev/null && expect '["b"]' "$(venues "$reader")"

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

echo 'Bulk deletion RETURNING users handles >500 roles, multi-user roles, concurrent updates, rollback, venue delete, and Redis outage'
redis SET "$other_user" '{"roles":[]}' >/dev/null
sql "INSERT INTO entities (id,name,parent) VALUES ('bulk_ent','BulkEnt','0000-0000-0000'), ('conc_ent','ConcEnt','0000-0000-0000');
     INSERT INTO venues (id,name,entity) VALUES ('v_bulk','VBulk','entity'), ('v_offline','VOff','entity');
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy)
     SELECT 'bulk-r-'||g, 'BR-'||g, '[\"bulk-u-'||g||'\"]', 'bulk_ent', '', 'allow' FROM generate_series(1,550) g;
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy)
     VALUES ('bulk-multi','BM','[\"bulk-m1\",\"bulk-m2\"]','bulk_ent','','allow'),
            ('conc-r-0','CR','[\"conc-u-0\"]','conc_ent','','allow'),
            ('v-bulk-role','VR','[\"bulk-v-user\"]','entity','v_bulk','allow'),
            ('v-off-role','VO','[\"bulk-off-user\"]','entity','v_offline','allow');
     CREATE FUNCTION reject_bulk_ent_del() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RAISE EXCEPTION ''reject bulk_ent delete''; END';
     CREATE CONSTRAINT TRIGGER reject_bulk_ent_del AFTER DELETE ON entities DEFERRABLE INITIALLY DEFERRED
     FOR EACH ROW WHEN (OLD.id = 'bulk_ent') EXECUTE FUNCTION reject_bulk_ent_del();"
bulk_keys=($(seq -f 'auth-cache:rbac-user:bulk-u-%g' 1 550) auth-cache:rbac-user:bulk-m1 auth-cache:rbac-user:bulk-m2)
printf '%s\n' "${bulk_keys[@]}" | awk '{print "SET", $1, "{}"}' | docker exec -i "$redis_id" redis-cli --pipe >/dev/null
redis MSET auth-cache:rbac-user:bulk-v-user '{}' auth-cache:rbac-user:conc-u-0 '{}' >/dev/null
mutate DELETE v1/entity/bulk_ent '' 500
expect 551 "$(sql "SELECT COUNT(*) FROM roles WHERE entity='bulk_ent'")"
expect 552 "$(redis EXISTS "${bulk_keys[@]}")"
sql "DROP TRIGGER reject_bulk_ent_del ON entities;"
mutate DELETE v1/entity/bulk_ent '' 200
expect 0 "$(sql "SELECT COUNT(*) FROM roles WHERE entity='bulk_ent'")"
expect 0 "$(redis EXISTS "${bulk_keys[@]}")"
expect 1 "$(redis EXISTS "$other_user")"

# Deterministic concurrent role creation + entity deletion (always asserts deletion & eviction)
mkfifo "$work/pg_in"
docker exec -i "$pg" psql -XqAt -v ON_ERROR_STOP=1 -U owprov -d "$db" < "$work/pg_in" >/dev/null & pg_pid=$!
exec 3>"$work/pg_in"
printf "BEGIN; LOCK TABLE entities IN ACCESS EXCLUSIVE MODE;\n" >&3
pg_observed=false
for ((i=0; i<50; i++)); do
    if [[ $(sql "SELECT COUNT(*) FROM pg_stat_activity WHERE datname='$db' AND state='idle in transaction' AND query LIKE '%LOCK TABLE entities%'") -ge 1 ]]; then
        pg_observed=true; break
    fi
    sleep 0.1
done
expect true "$pg_observed"
mutate DELETE v1/entity/conc_ent '' 200 & del_pid=$!
del_blocked=false
for ((i=0; i<50; i++)); do
    if [[ $(sql "SELECT COUNT(*) FROM pg_stat_activity WHERE datname='$db' AND wait_event='relation' AND query ILIKE '%from entities%'") -ge 1 ]]; then
        del_blocked=true; break
    fi
    sleep 0.1
done
expect true "$del_blocked"
redis SET auth-cache:rbac-user:conc-u-new '{}' >/dev/null
printf "INSERT INTO roles (id,name,users,entity,venue,managementPolicy) VALUES ('conc-r-new','CRN','[\"conc-u-new\"]','conc_ent','','allow'); COMMIT;\n" >&3
exec 3>&-
wait "$pg_pid" "$del_pid"
expect 0 "$(sql "SELECT COUNT(*) FROM roles WHERE entity='conc_ent'")"
expect 0 "$(redis EXISTS auth-cache:rbac-user:conc-u-0 auth-cache:rbac-user:conc-u-new)"

mutate DELETE v1/venue/v_bulk '' 200
expect 0 "$(redis EXISTS auth-cache:rbac-user:bulk-v-user)"
expect 1 "$(redis EXISTS "$other_user")"
# Non-array JSON scalar in roles.users rolls back entity/venue delete and preserves parent refs and Redis
sql "INSERT INTO entities (id,name,parent) VALUES ('bad_json_ent','BadJson','0000-0000-0000');
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy)
     VALUES ('bad-user-role','BUR','\"bad-user\"','bad_json_ent','','allow');"
redis SET auth-cache:rbac-user:bad-user '{}' >/dev/null
mutate DELETE v1/entity/bad_json_ent '' 500
expect 1 "$(sql "SELECT COUNT(*) FROM roles WHERE id='bad-user-role'")"
expect 1 "$(sql "SELECT COUNT(*) FROM entities WHERE id='bad_json_ent'")"
expect 1 "$(redis EXISTS auth-cache:rbac-user:bad-user)"
sql "UPDATE entities SET venues='[\"a\",\"b\",\"v_bad\"]' WHERE id='entity';
     INSERT INTO venues (id,name,entity,parent,managementPolicy) VALUES ('v_bad','VBad','entity','a','allow');
     UPDATE venues SET children='[\"v_bad\"]' WHERE id='a';
     UPDATE policies SET inUse='[\"ven:v_bad\"]' WHERE id='allow';
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy)
     VALUES ('v-bad-role','VBR','\"bad-user\"','entity','v_bad','allow');"
mutate DELETE v1/venue/v_bad '' 500
expect 1 "$(sql "SELECT COUNT(*) FROM roles WHERE id='v-bad-role'")"
expect 1 "$(sql "SELECT COUNT(*) FROM venues WHERE id='v_bad'")"
expect '["a","b","v_bad"]' "$(sql "SELECT venues FROM entities WHERE id='entity'")"
expect '["v_bad"]' "$(sql "SELECT children FROM venues WHERE id='a'")"
expect '["ven:v_bad"]' "$(sql "SELECT inUse FROM policies WHERE id='allow'")"
expect 1 "$(redis EXISTS auth-cache:rbac-user:bad-user)"
sql "DELETE FROM roles WHERE id IN ('bad-user-role','v-bad-role'); UPDATE entities SET venues='[\"a\",\"b\"]' WHERE id='entity'; UPDATE venues SET children='[]' WHERE id='a'; UPDATE policies SET inUse='[]' WHERE id='allow'; DELETE FROM venues WHERE id='v_bad'; DELETE FROM entities WHERE id='bad_json_ent';"
docker stop "$redis_id" >/dev/null
mutate DELETE v1/venue/v_offline '' 200
expect 0 "$(sql "SELECT COUNT(*) FROM roles WHERE venue='v_offline'")"

echo 'Indexed PostgreSQL GetRolesByUser handles 0/1/multi roles, exact matching, DB errors, and GIN plan'
sql "UPDATE policies SET entries='$grant' WHERE id='allow';
     UPDATE roles SET users='[\"$user\",\"$co_owner\"]', venue='b' WHERE id='role';
     INSERT INTO venues (id,name,entity) VALUES ('substring-only','Substring Only','entity');
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy) VALUES
     ('role-multi-2','RM2','[\"$user\"]','entity','a','allow'),
     ('role-substr','RS','[\"${user}-sub\",\"pre-${user}\"]','entity','substring-only','allow');
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy)
     SELECT 'idx-r-'||g, 'IR-'||g, '[\"idx-u-'||g||'\"]', 'entity', 'a', 'deny' FROM generate_series(1,10000) g;
     ANALYZE roles;"
gin_idx_check="SELECT COUNT(*) FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid JOIN pg_am am ON am.oid=c.relam JOIN pg_opclass opc ON opc.oid=i.indclass[0] WHERE c.relname='roles_users_gin_idx' AND i.indisvalid AND am.amname='gin' AND i.indpred IS NULL AND i.indnkeyatts=1 AND i.indnatts=1 AND i.indkey[0]=0 AND opc.opcname='jsonb_path_ops' AND regexp_replace(lower(pg_get_expr(i.indexprs, i.indrelid)), '[()[:space:]]', '', 'g')='users::jsonb'"
expect 1 "$(sql "$gin_idx_check")"
plan=$(sql "EXPLAIN (ANALYZE, BUFFERS) SELECT id,name,description,notes,created,modified,managementPolicy,users,inUse,tags,entity,venue FROM roles WHERE users::jsonb @> jsonb_build_array(CAST('$user' AS text));")
grep -q "roles_users_gin_idx" <<< "$plan" || { echo "Expected GIN index in plan: $plan" >&2; exit 1; }
# Redis is stopped here: exercises outage fallback directly against indexed PostgreSQL lookup
expect '["a","b"]' "$(venues "$reader")"
expect '["b"]' "$(venues "$reader" "$co_owner_token")"
sql "UPDATE roles SET users='[\"$user\"]' WHERE id='role';"
expect forbidden "$(venues "$reader" "$co_owner_token")"
# ReadErrors::Propagate failure must return 500, not empty-role 403
sql "ALTER TABLE roles RENAME COLUMN users TO users_bak;"
db_err_status=$(curl -ksS --max-time 10 -H "Authorization: Bearer user-admin-token" -o /dev/null -w '%{http_code}' "https://localhost:$reader/api/v1/venue")
sql "ALTER TABLE roles RENAME COLUMN users_bak TO users;"
expect 500 "$db_err_status"

echo 'Migration handles invalid concurrent index, malformed legacy users JSON, and idempotent re-runs'
sql "DROP INDEX roles_users_gin_idx;
     INSERT INTO roles (id,name,users,entity,venue,managementPolicy) VALUES ('bad-legacy','BL','{bad-json','entity','','deny');"
docker exec "$pg" psql -XqAt -U owprov -d "$db" -c "CREATE UNIQUE INDEX CONCURRENTLY roles_users_gin_idx ON roles (entity);" >/dev/null 2>&1 || true
expect 1 "$(sql "SELECT COUNT(*) FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid WHERE c.relname='roles_users_gin_idx' AND NOT i.indisvalid")"
mig_id=$(docker run -d --network host \
    -v "$certs:/owprov-data/certs:ro" -v "$certs/restapi-ca.pem:/usr/local/share/ca-certificates/restapi-ca-selfsigned.crt:ro" \
    -v "$work/owprov.tmpl:/owprov.properties.tmpl:ro" \
    -e TEMPLATE_CONFIG=true -e SELFSIGNED_CERTS=true -e KAFKA_ENABLE=false \
    -e STORAGE_TYPE=postgresql -e STORAGE_TYPE_POSTGRESQL_DATABASE="$db" -e STORAGE_TYPE_POSTGRESQL_PORT="${PGPORT:-5432}" \
    -e REDIS_HOST=127.0.0.1 -e REDIS_PORT="$redis_port" -e REDIS_CACHE_TTL=60 \
    -e RESTAPI_HOST_PORT=18007 -e SYSTEM_URI_PUBLIC="https://localhost:18007" \
    -e INTERNAL_RESTAPI_HOST_PORT=19007 -e SYSTEM_URI_PRIVATE="https://localhost:19007" \
    "${OWPROV_IMAGE:-owprov:test}")
containers+=("$mig_id")
mig_logged=false
for ((i=0; i<30; i++)); do
    if docker logs "$mig_id" 2>&1 | grep -q "Role 'bad-legacy' has invalid users JSON"; then
        mig_logged=true; break
    fi
    sleep 1
done
expect true "$mig_logged"
docker stop "$mig_id" >/dev/null
expect 0 "$(sql "SELECT COUNT(*) FROM pg_class WHERE relname='roles_users_gin_idx'")"
expect '{bad-json' "$(sql "SELECT users FROM roles WHERE id='bad-legacy'")"
sql "DELETE FROM roles WHERE id='bad-legacy';
     CREATE INDEX roles_users_gin_idx ON roles USING GIN ((inUse::jsonb) jsonb_path_ops);"
docker start "$redis_id" >/dev/null
wait_for_redis
redis SET service-registry:owsec:lab \
    "{\"instanceId\":\"lab\",\"type\":\"owsec\",\"privateEndPoint\":\"https://localhost:16001\",\"publicEndPoint\":\"https://localhost:16001\",\"accessKey\":\"testkey\",\"lastUpdate\":$(date +%s)}" >/dev/null
start_mig_instance() {
    local mport=$1 mname="mig_${1}_$$"
    docker run -d --name "$mname" --network host \
        -v "$certs:/owprov-data/certs:ro" -v "$certs/restapi-ca.pem:/usr/local/share/ca-certificates/restapi-ca-selfsigned.crt:ro" \
        -v "$work/owprov.tmpl:/owprov.properties.tmpl:ro" \
        -e TEMPLATE_CONFIG=true -e SELFSIGNED_CERTS=true -e KAFKA_ENABLE=false \
        -e STORAGE_TYPE=postgresql -e STORAGE_TYPE_POSTGRESQL_DATABASE="$db" -e STORAGE_TYPE_POSTGRESQL_PORT="${PGPORT:-5432}" \
        -e REDIS_HOST=127.0.0.1 -e REDIS_PORT="$redis_port" -e REDIS_CACHE_TTL=60 \
        -e RESTAPI_HOST_PORT="$mport" -e SYSTEM_URI_PUBLIC="https://localhost:$mport" \
        -e INTERNAL_RESTAPI_HOST_PORT="$((mport+1000))" -e SYSTEM_URI_PRIVATE="https://localhost:$((mport+1000))" \
        "${OWPROV_IMAGE:-owprov:test}" >/dev/null
    for ((i=0; i<40; i++)); do
        curl -kfs --max-time 2 -H 'Authorization: Bearer root-test-token' "https://localhost:$mport/api/v1/venue" >/dev/null && break
        sleep 1
    done
    curl -kfSs --max-time 3 -H 'Authorization: Bearer root-test-token' "https://localhost:$mport/api/v1/venue" >/dev/null
    docker stop "$mname" >/dev/null
}
containers+=("mig_18007_$$" "mig_18008_$$")
# Wrong valid GIN jsonb_path_ops index on another column is replaced with users::jsonb; second run is idempotent
start_mig_instance 18007
expect 1 "$(sql "$gin_idx_check")"
start_mig_instance 18008
expect 1 "$(sql "$gin_idx_check")"
docker rm -fv "mig_18007_$$" "mig_18008_$$" >/dev/null
# Simultaneous startup of two OWPROV replicas when index does not exist
sql "DROP INDEX roles_users_gin_idx;"
start_mig_instance 18007 & mp1=$!
start_mig_instance 18008 & mp2=$!
rc1=0 rc2=0
wait "$mp1" || rc1=$?
wait "$mp2" || rc2=$?
expect 0 "$rc1"
expect 0 "$rc2"
expect 1 "$(sql "$gin_idx_check")"
