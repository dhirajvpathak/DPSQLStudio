/* ============================================================================
   DPSQLStudio - Data Tools Test Pack
   Compare Datasets  +  Hierarchy Explorer
   ----------------------------------------------------------------------------
   No real tables needed: every dataset is built from DUAL, so the expected
   results are fixed and you can verify the tools against them.

   HOW TO USE
   1. Put the caret inside a block and press F5 to run it.
   2. Data > Save Result as Sheet...  and save it under the NAME shown in the
      block's header (e.g. BUDGET_2024).
   3. Repeat for every block. Saved sheets appear in each tool's Source/Dataset
      dropdown and in Data > Manage Local Sheets.
   4. Then follow the test steps in PART A (Compare) and PART B (Hierarchy).
   ============================================================================ */


/* ============================================================================
   PART A - COMPARE DATASETS
   Theme: 2024 sales plan vs reality, keyed by (REGION, PRODUCT).
          Two value columns (REVENUE, UNITS). Designed so that:
            - most keys match (with differences to find),
            - West/Gizmo is planned but never sold      -> "In A only",
            - East/Widget was sold but never planned    -> "In B only",
            - West/Widget is identical in both          -> no change.
   ============================================================================ */

-- ---- Save as: BUDGET_2024 -------------------------------------------------
SELECT 'North' AS region, 'Widget' AS product, 1000 AS revenue, 100 AS units FROM dual
UNION ALL SELECT 'North','Gadget',1500, 75 FROM dual
UNION ALL SELECT 'South','Widget', 800, 80 FROM dual
UNION ALL SELECT 'South','Gadget',1200, 60 FROM dual
UNION ALL SELECT 'West' ,'Widget', 900, 90 FROM dual
UNION ALL SELECT 'West' ,'Gizmo' , 600, 30 FROM dual;   -- planned only

-- ---- Save as: ACTUAL_2024 -------------------------------------------------
SELECT 'North' AS region, 'Widget' AS product, 1100 AS revenue, 105 AS units FROM dual
UNION ALL SELECT 'North','Gadget',1500, 70 FROM dual   -- units changed only
UNION ALL SELECT 'South','Widget', 700, 70 FROM dual
UNION ALL SELECT 'South','Gadget',1300, 65 FROM dual
UNION ALL SELECT 'West' ,'Widget', 900, 90 FROM dual   -- identical -> no change
UNION ALL SELECT 'East' ,'Widget', 500, 50 FROM dual;  -- sold, never planned

/* ----------------------------------------------------------------------------
   TEST A1 - Value variance (multi-key, multi-value)
   Data > Compare Datasets...
     Comparison    : Value variance (key + value, DIFF & %VAR)
     Dataset A     : Source BUDGET_2024 | Key = REGION, PRODUCT | Value = REVENUE, UNITS
     Dataset B     : Source ACTUAL_2024 | Key = REGION, PRODUCT | Value = REVENUE, UNITS
     Variance keys : Left (all A rows)
   (Tip: in each list box, multi-select with Ctrl-click. Keys and values are
    matched in order, so select REGION then PRODUCT on both sides; REVENUE then
    UNITS on both sides.)

   EXPECTED (kept as a "Compare (temp)" sheet):
     KEY            REVENUE(A) REVENUE(B) REV DIFF  REV %VAR   UNITS(A) UNITS(B) U DIFF  U %VAR
     North | Widget   1000       1100       100      10%        100      105      5      5%
     North | Gadget   1500       1500         0      0%          75       70     -5     -6.66667%
     South | Widget    800        700      -100     -12.5%       80       70    -10    -12.5%
     South | Gadget   1200       1300       100      8.33333%    60       65      5      8.33333%
     West  | Widget    900        900         0      0%          90       90      0      0%
     West  | Gizmo     600      (no match)  -600    -100%        30    (no match) -30   -100%
     TOTAL            6000       5500       -500                435      400     -35

   Then change ONLY "Variance keys":
     Inner (matched only) -> West|Gizmo disappears (TOTAL becomes 5400 / 5500... i.e. A-only row gone).
     Full  (A + B-only)   -> also adds  East|Widget as "(no match)" on the A side.
---------------------------------------------------------------------------- */

/* ----------------------------------------------------------------------------
   TEST A2 - Changed cells  (which fields actually moved?)
     Comparison : Changed cells (matched keys, all common columns)
     A=BUDGET_2024, B=ACTUAL_2024, Key = REGION, PRODUCT   (no value column needed)

   EXPECTED - one row per differing cell, matched keys only (West|Widget omitted,
   East/Gizmo excluded as unmatched):
     KEY            COLUMN    A VALUE  B VALUE
     North | Widget REVENUE   1000     1100
     North | Widget UNITS     100      105
     North | Gadget UNITS     75       70
     South | Widget REVENUE   800      700
     South | Widget UNITS     80       70
     South | Gadget REVENUE   1200     1300
     South | Gadget UNITS     60       65
   (7 changed cells across 2 common columns.)
---------------------------------------------------------------------------- */

/* ----------------------------------------------------------------------------
   TEST A3 - Set membership (switch the Comparison dropdown; Key = REGION, PRODUCT)
     In A only (A minus B) -> West | Gizmo
     In B only (B minus A) -> East | Widget
     In both (intersect)   -> the 5 shared (REGION,PRODUCT) rows
     All keys (union)      -> 7 keys, each tagged A only / B only / Both
     Duplicate keys in A   -> none (see TEST A4 to make one)
---------------------------------------------------------------------------- */

-- ---- Save as: ACTUAL_DUP  (for TEST A4: duplicate-key data-quality check) --
SELECT 'North' AS region, 'Widget' AS product, 1100 AS revenue, 105 AS units FROM dual
UNION ALL SELECT 'North','Widget',1050,100 FROM dual   -- duplicate (REGION,PRODUCT)!
UNION ALL SELECT 'South','Gadget',1300, 65 FROM dual;
/* TEST A4 - Duplicate keys in A
     Comparison : Duplicate keys in A (count)
     A = ACTUAL_DUP, Key = REGION, PRODUCT
   EXPECTED:
     KEY            COUNT
     North | Widget 2
*/

/* ----------------------------------------------------------------------------
   TEST A5 - Fuzzy key matching
     Re-run TEST A1/A3 but tick "Match keys ignoring case && spaces".
     Because BUDGET uses 'North' and (if you edit one) '  north ' would still
     match, the tool treats keys case- and space-insensitively.
---------------------------------------------------------------------------- */


/* ============================================================================
   PART B - HIERARCHY EXPLORER
   ============================================================================ */

/* ----------------------------------------------------------------------------
   B1 - A real 3-level product category tree (single tree, several branches).
---------------------------------------------------------------------------- */

-- ---- Save as: CATEGORY -----------------------------------------------------
SELECT 1 AS cat_id, 'Electronics' AS cat_name, CAST(NULL AS NUMBER) AS parent_id FROM dual
UNION ALL SELECT 2,'Computers'  , 1 FROM dual
UNION ALL SELECT 3,'Laptops'    , 2 FROM dual
UNION ALL SELECT 4,'Desktops'   , 2 FROM dual
UNION ALL SELECT 5,'Phones'     , 1 FROM dual
UNION ALL SELECT 6,'Android'    , 5 FROM dual
UNION ALL SELECT 7,'iOS'        , 5 FROM dual
UNION ALL SELECT 8,'Accessories', 1 FROM dual
UNION ALL SELECT 9,'Cables'     , 8 FROM dual;

/* ----------------------------------------------------------------------------
   TEST B1 - Top-down tree
   Data > Hierarchy Explorer...
     Source              : CATEGORY
     Child key(s)        : CAT_ID
     Parent key(s)       : PARENT_ID
     Start               : Roots (auto)
     Direction           : Top-down (descendants)
     Indent label column : CAT_NAME
     Add LEVEL: yes   Add PATH: yes   Max depth: 10

   EXPECTED (depth-first; CAT_NAME indented 4 spaces per level):
     LEVEL  PATH        CAT_ID  CAT_NAME           PARENT_ID
     1      /1          1       Electronics
     2      /1/2        2           Computers      1
     3      /1/2/3      3               Laptops    2
     3      /1/2/4      4               Desktops   2
     2      /1/5        5           Phones         1
     3      /1/5/6      6               Android    5
     3      /1/5/7      7               iOS        5
     2      /1/8        8           Accessories    1
     3      /1/8/9      9               Cables     8
   Status: "Hierarchy: 9 rows, max level 3, 1 start node(s)."

   VARIATIONS on the same sheet:
     - Start = specific value, Value = 5  -> only Phones, Android, iOS.
     - Direction = Bottom-up (ancestors), Start value = 3 -> Laptops > Computers > Electronics.
     - Max depth = 2 -> Laptops/Desktops/Android/iOS/Cables drop off (truncated).
---------------------------------------------------------------------------- */

/* ----------------------------------------------------------------------------
   B2 - SCOPE demo: a chart of accounts where ACCT numbers are only unique
        WITHIN a company. ACME and GLOBEX both have an account "1" and "2".
        Without a scope the parent links would cross companies; with
        Scope = COMPANY each company is walked as its own independent tree.
---------------------------------------------------------------------------- */

-- ---- Save as: ACCOUNTS -----------------------------------------------------
SELECT 'ACME'   AS company, 1  AS acct, 'Assets'      AS acct_name, CAST(NULL AS NUMBER) AS parent_acct FROM dual
UNION ALL SELECT 'ACME'  ,11,'Cash'        , 1 FROM dual
UNION ALL SELECT 'ACME'  ,12,'Receivables' , 1 FROM dual
UNION ALL SELECT 'ACME'  , 2,'Liabilities' , CAST(NULL AS NUMBER) FROM dual
UNION ALL SELECT 'ACME'  ,21,'Payables'    , 2 FROM dual
UNION ALL SELECT 'GLOBEX', 1,'Assets'      , CAST(NULL AS NUMBER) FROM dual
UNION ALL SELECT 'GLOBEX',11,'Bank'        , 1 FROM dual
UNION ALL SELECT 'GLOBEX', 2,'Liabilities' , CAST(NULL AS NUMBER) FROM dual;

/* ----------------------------------------------------------------------------
   TEST B2 - Scoped hierarchy
     Source              : ACCOUNTS
     Child key(s)        : ACCT
     Parent key(s)       : PARENT_ACCT
     Scope (optional)    : COMPANY
     Start               : Roots (auto)
     Direction           : Top-down (descendants)
     Indent label column : ACCT_NAME      Add LEVEL: yes   Add PATH: yes

   EXPECTED (two independent trees; ACCT 1/2 in ACME never link to GLOBEX):
     LEVEL  COMPANY  ACCT  ACCT_NAME          PARENT_ACCT
     1      ACME     1     Assets
     2      ACME     11        Cash           1
     2      ACME     12        Receivables    1
     1      ACME     2     Liabilities
     2      ACME     21        Payables       2
     1      GLOBEX   1     Assets
     2      GLOBEX   11        Bank           1
     1      GLOBEX   2     Liabilities
   Status: 4 start node(s) (ACME 1, ACME 2, GLOBEX 1, GLOBEX 2).
   Try clearing the Scope to see the difference - links would wrongly cross companies.
---------------------------------------------------------------------------- */

/* ----------------------------------------------------------------------------
   B3 - Cycle safety (optional). Save this as CATEGORY_CYCLE and run TEST B1
        settings on it: row 1's parent is 3, and 3 descends from 1, forming a
        loop. The tool must STOP and report cycles in the status line, not hang.
---------------------------------------------------------------------------- */

-- ---- Save as: CATEGORY_CYCLE ----------------------------------------------
SELECT 1 AS cat_id, 'Electronics' AS cat_name, 3 AS parent_id FROM dual   -- 1 -> 3 (cycle)
UNION ALL SELECT 2,'Computers', 1 FROM dual
UNION ALL SELECT 3,'Laptops'  , 2 FROM dual;   -- 3 -> 2 -> 1 -> 3 ...
/* EXPECTED: it emits the chain once and the status line notes "1 cycle(s)". */
