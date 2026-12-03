# DPSQLStudio — Data Tools Walkthrough (VLOOKUP, Pivot, Hierarchy, Compare)

Concrete steps **and expected output** for the four most-asked tools, using small
employee and BOM datasets. Everything below is reproducible — paste the setup,
run the queries, and you should see the same results.

> How these tools get their data:
> - **VLOOKUP, Pivot, Compare** work on **Sheets** — snapshots you make with
>   **Data ▸ Save Result as Sheet** after running a query.
> - **Hierarchy Explorer** works on the **current result grid** and needs a
>   parent column and a child column.

---

## 0. Setup (run once)

```sql
CREATE TABLE demo_emp (
  emp_id   NUMBER PRIMARY KEY,
  name     VARCHAR2(40),
  job      VARCHAR2(20),
  dept_id  NUMBER,
  mgr_id   NUMBER,
  salary   NUMBER
);
INSERT INTO demo_emp VALUES (100,'King','PRESIDENT',10,NULL,24000);
INSERT INTO demo_emp VALUES (101,'Kochhar','MANAGER',10,100,17000);
INSERT INTO demo_emp VALUES (102,'De Haan','MANAGER',20,100,17000);
INSERT INTO demo_emp VALUES (103,'Hunold','ANALYST',20,102,9000);
INSERT INTO demo_emp VALUES (104,'Ernst','ANALYST',20,103,6000);
INSERT INTO demo_emp VALUES (105,'Lorentz','CLERK',20,103,4200);
INSERT INTO demo_emp VALUES (106,'Mourgos','MANAGER',30,100,5800);
INSERT INTO demo_emp VALUES (107,'Rajs','CLERK',30,106,3500);

CREATE TABLE demo_dept (
  dept_id   NUMBER PRIMARY KEY,
  dept_name VARCHAR2(30)
);
INSERT INTO demo_dept VALUES (10,'Executive');
INSERT INTO demo_dept VALUES (20,'IT');
INSERT INTO demo_dept VALUES (30,'Shipping');

-- BOM: a bicycle assembly broken into sub-assemblies and parts
CREATE TABLE demo_bom (
  parent_item VARCHAR2(30),
  child_item  VARCHAR2(30),
  qty         NUMBER
);
INSERT INTO demo_bom VALUES ('BICYCLE','FRAME',1);
INSERT INTO demo_bom VALUES ('BICYCLE','WHEEL',2);
INSERT INTO demo_bom VALUES ('BICYCLE','SEAT',1);
INSERT INTO demo_bom VALUES ('WHEEL','RIM',1);
INSERT INTO demo_bom VALUES ('WHEEL','TIRE',1);
INSERT INTO demo_bom VALUES ('WHEEL','SPOKE',32);
INSERT INTO demo_bom VALUES ('FRAME','TUBE',4);
INSERT INTO demo_bom VALUES ('FRAME','WELD',8);
COMMIT;
```

---

## 1. VLOOKUP — pull department names onto employees

Goal: each employee row should show its **dept_name**, looked up from `demo_dept`.

**Steps**
1. Run `SELECT emp_id, name, dept_id, salary FROM demo_emp;`
   → **Data ▸ Save Result as Sheet** → name it `Emp`.
2. Run `SELECT dept_id, dept_name FROM demo_dept;`
   → **Data ▸ Save Result as Sheet** → name it `Dept`.
3. **Data ▸ VLOOKUP**. Lookup sheet = `Dept`, key column = `dept_id`,
   return column = `dept_name`. Match into `Emp` on `dept_id`.

**Expected output**

| emp_id | name    | dept_id | salary | dept_name |
|-------:|---------|--------:|-------:|-----------|
| 100    | King    | 10      | 24000  | Executive |
| 101    | Kochhar | 10      | 17000  | Executive |
| 102    | De Haan | 20      | 17000  | IT        |
| 103    | Hunold  | 20      | 9000   | IT        |
| 104    | Ernst   | 20      | 6000   | IT        |
| 105    | Lorentz | 20      | 4200   | IT        |
| 106    | Mourgos | 30      | 5800   | Shipping  |
| 107    | Rajs    | 30      | 3500   | Shipping  |

(A dept_id with no match in `Dept` would come back blank — that's how you spot orphans.)

---

## 2. Pivot — salary by department × job

Goal: a matrix of **total salary** with departments down the side and jobs across the top.

**Steps**
1. Run `SELECT dept_id, job, salary FROM demo_emp;` → save as Sheet `EmpPay` (or pivot the live grid).
2. **Data ▸ Pivot**. Row field = `dept_id`, Column field = `job`,
   Value = `salary`, Aggregate = **SUM**.

**Expected output**

| dept_id | PRESIDENT | MANAGER | ANALYST | CLERK |
|--------:|----------:|--------:|--------:|------:|
| 10      | 24000     | 17000   |         |       |
| 20      |           | 17000   | 15000   | 4200  |
| 30      |           | 5800    |         | 3500  |

Switch Aggregate to **COUNT** and you get headcount per dept×job instead.

---

## 3. Hierarchy Explorer — employee org chart

Goal: see who reports to whom, as an expandable tree, from `mgr_id → emp_id`.

**Steps**
1. Run a query that produces a **parent column** and a **child column**:
   ```sql
   SELECT mgr_id AS parent, name AS child FROM demo_emp;
   ```
2. **Data ▸ Hierarchy Explorer**. Parent = `parent`, Child = `child`.
   (Rows whose parent is NULL — King — become the roots.)

**Expected output (tree)**

```
King (100)
├─ Kochhar (101)
└─ De Haan (102)
   └─ Hunold (103)
      ├─ Ernst (104)
      └─ Lorentz (105)
Mourgos (106)        <- reports to King too; shown under King if you include the id
└─ Rajs (107)
```

Tip: to label nodes with both id and name, select
`SELECT mgr_id AS parent, name || ' (' || emp_id || ')' AS child FROM demo_emp;`

---

## 4. Hierarchy Explorer — BOM (bill of materials)

Goal: explode the bicycle assembly into its sub-assemblies and parts.

**Steps**
1. Run `SELECT parent_item AS parent, child_item AS child, qty FROM demo_bom;`
2. **Data ▸ Hierarchy Explorer**. Parent = `parent`, Child = `child`.

**Expected output (tree)**

```
BICYCLE
├─ FRAME (x1)
│  ├─ TUBE (x4)
│  └─ WELD (x8)
├─ WHEEL (x2)
│  ├─ RIM (x1)
│  ├─ TIRE (x1)
│  └─ SPOKE (x32)
└─ SEAT (x1)
```

This is the classic parent/child explosion: WHEEL is both a child of BICYCLE and a
parent of RIM/TIRE/SPOKE, and the Explorer nests it automatically.

---

## 5. Compare Datasets — before vs after a raise

Goal: see exactly which employees changed after a pay adjustment.

**Steps**
1. Run `SELECT emp_id, name, salary FROM demo_emp;` → save as Sheet `Pay_Before`.
2. Apply a change and commit:
   ```sql
   UPDATE demo_emp SET salary = salary * 1.10 WHERE dept_id = 20;  -- IT gets +10%
   INSERT INTO demo_emp VALUES (108,'Taylor','CLERK',30,106,3300); -- a new hire
   DELETE FROM demo_emp WHERE emp_id = 101;                        -- Kochhar leaves
   COMMIT;
   ```
3. Run the same `SELECT emp_id, name, salary FROM demo_emp;` again → save as `Pay_After`.
4. **Data ▸ Compare Datasets**. Left = `Pay_Before`, Right = `Pay_After`, key = `emp_id`.

**Expected output**

| emp_id | status   | salary (before) | salary (after) |
|-------:|----------|----------------:|---------------:|
| 103    | CHANGED  | 9000            | 9900           |
| 104    | CHANGED  | 6000            | 6600           |
| 105    | CHANGED  | 4200            | 4620           |
| 101    | REMOVED  | 17000           | —              |
| 108    | ADDED    | —               | 3300           |

Unchanged rows (100, 102, 106, 107) are hidden or shown as "SAME" depending on the
"show only differences" toggle in the dialog.

---

## Cleanup

```sql
DROP TABLE demo_emp;
DROP TABLE demo_dept;
DROP TABLE demo_bom;
```

> The exact field labels inside each dialog may read slightly differently than above
> (e.g. "lookup column" vs "key column"). If any dialog differs, tell me which one and
> I'll match the wording precisely to the build.
