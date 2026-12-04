-- Migration: 002_inventory_modified_serial_idx.sql
-- Description: Create composite index on inventory (modified, serialnumber) for delta and keyset sync queries.
-- Must execute OUTSIDE an explicit transaction block (CONCURRENTLY requirement).

CREATE INDEX CONCURRENTLY IF NOT EXISTS inventory_modified_serial_index
ON inventory (modified ASC, serialnumber ASC);
