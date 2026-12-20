-- pgdiff: locale C.UTF-8
-- PostgreSQL 19.0's contrib/pg_trgm/sql/pg_utf8_trgm.sql (PostgreSQL License, see
-- dsl-engine/sql/lib/pg_port/COPYRIGHT), its \copy of data/trgm_utf8.data as an
-- INSERT, in a C.UTF-8 database; then queries of the index (R2, L1).
CREATE EXTENSION pg_trgm;
SELECT getdatabaseencoding() <> 'UTF8' AS skip_test;

-- Index 50 translations of the word "Mathematics"
CREATE TEMP TABLE mb (s text);
INSERT INTO mb VALUES ('Mathematics'),
('数学'),
('गणित'),
('Matemáticas'),
('رياضيات'),
('Mathématiques'),
('গণিত'),
('Matemática'),
('Математика'),
('ریاضی'),
('Matematika'),
('Mathematik'),
('数学'),
('Mathematics'),
('गणित'),
('గణితం'),
('Matematik'),
('கணிதம்'),
('數學'),
('Toán học'),
('Matematika'),
('数学'),
('수학'),
('ریاضی'),
('Lissafi'),
('Hisabati'),
('Matematika'),
('Matematica'),
('ریاضی'),
('ಗಣಿತ'),
('ગણિત'),
('คณิตศาสตร์'),
('ሂሳብ'),
('गणित'),
('ਗਣਿਤ'),
('數學'),
('数学'),
('Iṣiro'),
('數學'),
('သင်္ချာ'),
('Herrega'),
('رياضي'),
('गणित'),
('Математика'),
('Matematyka'),
('ഗണിതം'),
('Matematika'),
('رياضي'),
('Matematika'),
('Matematică');
CREATE INDEX ON mb USING gist(s gist_trgm_ops);
SET enable_seqscan = off;
SELECT s, similarity(s, 'matematika') AS sml FROM mb WHERE s % 'matematika' ORDER BY sml DESC, s;
SELECT s FROM mb WHERE s ILIKE '%МАТЕМ%' ORDER BY s;
SELECT s FROM mb WHERE s LIKE '%数%' ORDER BY s;
SELECT s FROM mb WHERE 'mathem' <% s ORDER BY s;
SELECT s, s <-> 'Mathematik' AS d FROM mb ORDER BY d, s LIMIT 5;
SELECT show_trgm('Математика'), show_trgm('ΜΑΘΗΜΑΤΙΚΆ');
