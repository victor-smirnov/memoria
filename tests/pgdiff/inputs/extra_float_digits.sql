-- F66: extra_float_digits, float8out's and float4out's.
CREATE TABLE fd(f float8, r real);
INSERT INTO fd VALUES (0.1 + 0.2, 0.1::real + 0.2::real), (1e15, 1e6), (1.0/3, 1.0/3), (123456789.123456789, 1234.5678),
  (1e-5, 1e-5), (-2.5e300, 3.4e38), ('Infinity', '-Infinity'), ('NaN', 'NaN'), (0, -0.0::real), (100, 100);
SHOW extra_float_digits;
SELECT f, r FROM fd;
SET extra_float_digits = 0;
SELECT f, r FROM fd;
SELECT (0.1::float8 + 0.2)::text, 1.0::float8 / 3 || '';
SET extra_float_digits = -3;
SELECT f, r FROM fd;
SET extra_float_digits = -15;
SELECT f, r FROM fd;
SET extra_float_digits = 2;
SELECT f, r FROM fd;
SET extra_float_digits = 3;
SELECT f, r FROM fd;
BEGIN;
SET LOCAL extra_float_digits = 0;
SELECT 0.1::float8 + 0.2;
COMMIT;
SELECT 0.1::float8 + 0.2;
