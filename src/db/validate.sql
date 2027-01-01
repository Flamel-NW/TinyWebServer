SELECT 1 FROM information_schema.tables t
JOIN information_schema.columns u USING (table_schema, table_name)
JOIN information_schema.columns h USING (table_schema, table_name)
WHERE t.table_schema = DATABASE() AND t.table_name = 'user' AND t.engine = 'InnoDB'
  AND u.column_name = 'username' AND u.data_type = 'varbinary'
  AND u.character_maximum_length >= 100 AND u.is_nullable = 'NO'
  AND h.column_name = 'password_hash' AND h.data_type = 'varchar'
  AND h.character_maximum_length >= 128 AND h.is_nullable = 'NO'
  AND NOT EXISTS (SELECT 1 FROM information_schema.columns
                  WHERE table_schema = DATABASE() AND table_name = 'user' AND column_name = 'passwd')
  AND EXISTS (SELECT 1 FROM information_schema.statistics
              WHERE table_schema = DATABASE() AND table_name = 'user' AND non_unique = 0
              GROUP BY index_name HAVING COUNT(*) = 1 AND MAX(column_name) = 'username'
              AND MAX(sub_part) IS NULL)
