/* ============================================================================
   DPSQLStudio - real test tables for the Compare and Hierarchy data tools.
   Run this whole file once with  F8 (Query > Execute as Script).
   It creates 3 tables, fills them with realistic data, and commits.
   Then follow the STEPS at the bottom.
   ============================================================================ */

-- On the FIRST run these 3 DROP lines error with "ORA-00942: table ... does not
-- exist". That is harmless. (Re-runs will drop and recreate cleanly.)
DROP TABLE emp_salary_2023;
DROP TABLE emp_salary_2024;
DROP TABLE employees;


/* ---- Table 1 + 2 : payroll for two years (for COMPARE) -------------------- */
CREATE TABLE emp_salary_2023 (
    emp_id      NUMBER,
    emp_name    VARCHAR2(40),
    department  VARCHAR2(20),
    salary      NUMBER
);

CREATE TABLE emp_salary_2024 (
    emp_id      NUMBER,
    emp_name    VARCHAR2(40),
    department  VARCHAR2(20),
    salary      NUMBER
);

-- 2023 payroll (8 people)
INSERT ALL
  INTO emp_salary_2023 VALUES (101,'Sarah Chen'  ,'Engineering',120000)
  INTO emp_salary_2023 VALUES (102,'David Park'  ,'Engineering',110000)
  INTO emp_salary_2023 VALUES (103,'Maria Lopez' ,'Sales'      , 95000)
  INTO emp_salary_2023 VALUES (104,'James Wilson','Engineering', 90000)
  INTO emp_salary_2023 VALUES (105,'Aisha Khan'  ,'Engineering', 88000)
  INTO emp_salary_2023 VALUES (106,'Tom Becker'  ,'Sales'      , 85000)
  INTO emp_salary_2023 VALUES (107,'Lily Nguyen' ,'Engineering', 72000)
  INTO emp_salary_2023 VALUES (108,'Omar Haddad' ,'Support'    , 65000)   -- leaves in 2024
SELECT 1 FROM dual;

-- 2024 payroll: raises, one dept move, 108 left, 109 joined
INSERT ALL
  INTO emp_salary_2024 VALUES (101,'Sarah Chen'  ,'Engineering',132000)   -- raise
  INTO emp_salary_2024 VALUES (102,'David Park'  ,'Engineering',110000)   -- unchanged
  INTO emp_salary_2024 VALUES (103,'Maria Lopez' ,'Sales'      , 99000)   -- raise
  INTO emp_salary_2024 VALUES (104,'James Wilson','Engineering', 90000)   -- unchanged
  INTO emp_salary_2024 VALUES (105,'Aisha Khan'  ,'Engineering', 92000)   -- raise
  INTO emp_salary_2024 VALUES (106,'Tom Becker'  ,'Marketing'  , 90000)   -- moved dept + raise
  INTO emp_salary_2024 VALUES (107,'Lily Nguyen' ,'Engineering', 78000)   -- raise
  INTO emp_salary_2024 VALUES (109,'Nina Patel'  ,'Sales'      , 70000)   -- new hire
SELECT 1 FROM dual;


/* ---- Table 3 : org chart, self-referencing (for HIERARCHY) ---------------- */
CREATE TABLE employees (
    emp_id      NUMBER PRIMARY KEY,
    emp_name    VARCHAR2(40),
    title       VARCHAR2(40),
    manager_id  NUMBER          -- points to emp_id of the manager; NULL = top
);

INSERT ALL
  INTO employees VALUES ( 1,'Sarah Chen'   ,'CEO'           , NULL)
  INTO employees VALUES ( 2,'David Park'   ,'VP Engineering', 1)
  INTO employees VALUES ( 3,'Maria Lopez'  ,'VP Sales'      , 1)
  INTO employees VALUES ( 4,'James Wilson' ,'Eng Manager'   , 2)
  INTO employees VALUES ( 5,'Aisha Khan'   ,'Eng Manager'   , 2)
  INTO employees VALUES ( 6,'Tom Becker'   ,'Sales Manager' , 3)
  INTO employees VALUES ( 7,'Lily Nguyen'  ,'Engineer'      , 4)
  INTO employees VALUES ( 8,'Omar Haddad'  ,'Engineer'      , 4)
  INTO employees VALUES ( 9,'Grace Kim'    ,'Engineer'      , 5)
  INTO employees VALUES (10,'Carlos Mendez','Sales Rep'     , 6)
  INTO employees VALUES (11,'Emma Stone'   ,'Sales Rep'     , 6)
SELECT 1 FROM dual;

COMMIT;


/* ============================================================================
   STEPS
   ----------------------------------------------------------------------------
   COMPARE DATASETS (2023 payroll vs 2024 payroll)
     1. Run:  SELECT * FROM emp_salary_2023;   (F5)
        Data > Save Result as Sheet... -> name it  SAL2023
     2. Run:  SELECT * FROM emp_salary_2024;   (F5)
        Data > Save Result as Sheet... -> name it  SAL2024
     3. Data > Compare Datasets...
          Comparison : Value variance (key + value, DIFF & %VAR)
          Dataset A  : Source SAL2023 | Key = EMP_ID | Value = SALARY
          Dataset B  : Source SAL2024 | Key = EMP_ID | Value = SALARY
          Variance keys : Left (all A rows)   -> Run
        Expect: a raise/diff per person; 108 Omar = -65000 (-100%, no match);
                TOTAL salary 725000 -> 691000, DIFF -34000.
     4. Re-open, set Comparison = "Changed cells" -> Run
        Expect 6 rows, including 106 DEPARTMENT  Sales -> Marketing.
     5. Try Comparison = "In A only" (-> 108 Omar, the leaver)
            and "In B only" (-> 109 Nina, the new hire).

   HIERARCHY EXPLORER (org chart)
     1. Run:  SELECT * FROM employees;   (F5)
     2. Data > Hierarchy Explorer...
          Source              : Current result
          Child key(s)        : EMP_ID
          Parent key(s)       : MANAGER_ID
          Indent label column : EMP_NAME
          Add LEVEL: yes   Add PATH: yes   Start: Roots   Direction: Top-down
          -> Run
        Expect a 4-level org tree: Sarah Chen (CEO) -> VPs -> Managers ->
        Engineers/Reps, EMP_NAME indented by level, 11 rows, max level 4.
   ============================================================================ */
