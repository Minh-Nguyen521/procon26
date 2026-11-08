#!/bin/zsh
# probe.sh — quick authenticated API probe
TOKEN=$(grep HEXUDON_TOKEN /Users/minh/Code/Project/PROCON26/.env | cut -d= -f2)
BASE="https://hexudon.hairbui76.id.vn"
GID="c57bfe4b-55ef-416f-893f-1ccaf86a8b87"
EP="$1"
curl -s -m 15 -H "Authorization: Bearer $TOKEN" "$BASE/api/game/$EP?game_id=$GID"
