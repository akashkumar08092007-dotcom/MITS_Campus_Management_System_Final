#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
if [ -f .env ]; then
  set -a
  # shellcheck disable=SC1091
  . ./.env
  set +a
fi
DB="${MITS_DB:-data/mits.db}"
if [ ! -f "$DB" ]; then
  echo "Database not found: $DB" >&2
  exit 1
fi
mkdir -p backups
STAMP="$(date +%Y%m%d-%H%M%S)"
sqlite3 "$DB" ".backup 'backups/mits-$STAMP.db'"
echo "Backup created: backups/mits-$STAMP.db"
