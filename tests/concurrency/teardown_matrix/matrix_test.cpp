// Teardown matrix (.mydocs/plans/plan-concurrency-model.md, section 9.2).
//
// The cells live in cells_router.json, cells_client.json and cells_server.json; the
// object files matrix_router.cpp, matrix_client.cpp and matrix_server.cpp run them.
// README.md describes the cell statuses, the three effects and run_cells.py.

#include <cstdlib>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "matrix.hpp"

#include <catch2/catch_test_macros.hpp>

namespace
{
// ctest arms Catch2's Bazel JUnit reporting through these keys. Armed, this binary hangs
// before the first cell completes (repro: mac and qemu x86_64 with the keys set;
// 457/457 cells without them). The matrix reports through ctest's junit, so strip the
// keys before the Catch2 session sees them; static initialization runs before main.
struct StripBazelReportEnv
{
  StripBazelReportEnv()
  {
#if defined(_WIN32)
    // The MSVC CRT drops a variable when putenv receives an empty value.
    _putenv("BAZEL_TEST=");
    _putenv("XML_OUTPUT_FILE=");
#else
    unsetenv("BAZEL_TEST");
    unsetenv("XML_OUTPUT_FILE");
#endif
  }
};
const StripBazelReportEnv kStripBazelReportEnv;
}  // namespace

namespace
{

using cm_matrix::Cell;
using cm_matrix::CellStatus;
using cm_matrix::CellTable;
using cm_matrix::TableEntry;

auto statusName(CellStatus status) -> std::string
{
  switch (status)
  {
    case CellStatus::kPass:
      return "pass";
    case CellStatus::kPrefix:
      return "prefix";
    case CellStatus::kNotApplicable:
      return "na";
    case CellStatus::kUnimplemented:
      return "unimplemented";
  }
  return "unknown";
}

/// Every problem that makes the three tables disagree with the axes of plan section 9.2 or with the object files.
auto tableProblems(const std::vector<CellTable> &tables) -> std::vector<std::string>
{
  std::vector<std::string> problems;

  std::map<std::string, std::string> tableOfObject;
  for (const CellTable &table : tables)
  {
    for (const std::string &object : table.objects)
    {
      if (!cm_matrix::isAxisValue(cm_matrix::kObjects, object))
      {
        problems.push_back(table.file + ": lists the unknown object \"" + object + "\"");
        continue;
      }
      const auto [it, inserted] = tableOfObject.emplace(object, table.file);
      if (!inserted)
      {
        problems.push_back(table.file + ": lists the object \"" + object + "\", which " + it->second + " lists too");
      }
    }
  }
  for (const std::string_view object : cm_matrix::kObjects)
  {
    if (tableOfObject.find(std::string(object)) == tableOfObject.end())
    {
      problems.push_back("no table lists the object \"" + std::string(object) + "\"");
    }
    if (!cm_matrix::findObject(object).has_value())
    {
      problems.push_back("no object file registers the object \"" + std::string(object) + "\"");
    }
  }

  std::map<std::string, std::string> seen;
  for (const CellTable &table : tables)
  {
    for (const TableEntry &entry : table.entries)
    {
      const std::string where = table.file + ": " + entry.id;
      const std::optional<Cell> cell = cm_matrix::parseCellId(entry.id);
      if (!cell.has_value())
      {
        problems.push_back(where + ": unknown cell id (expected object/state/origin/action from the axes of plan 9.2)");
        continue;
      }
      const auto [it, inserted] = seen.emplace(entry.id, table.file);
      if (!inserted)
      {
        problems.push_back(where + ": listed again (first in " + it->second + ")");
        continue;
      }
      const auto owner = tableOfObject.find(cell->object);
      if (owner != tableOfObject.end() && owner->second != table.file)
      {
        problems.push_back(where + ": belongs to " + owner->second + ", which lists the object \"" + cell->object + "\"");
      }

      const bool needsReason = entry.status == CellStatus::kNotApplicable || entry.status == CellStatus::kUnimplemented;
      if (needsReason && entry.reason.empty())
      {
        problems.push_back(where + ": status " + statusName(entry.status) + " needs a non-empty reason");
      }
      if (entry.status == CellStatus::kPrefix && entry.observed.empty())
      {
        problems.push_back(where + ": status prefix needs the observed result (run_cells.py --write-observed)");
      }
      if (!entry.sanitizer.empty() && (entry.status != CellStatus::kPrefix || (entry.sanitizer != "address" && entry.sanitizer != "thread")))
      {
        problems.push_back(where + ": \"sanitizer\" is only for prefix cells and is \"address\" or \"thread\"");
      }
      if (!entry.intermittent.empty() && entry.status != CellStatus::kPrefix)
      {
        problems.push_back(where + ": \"intermittent\" is only for prefix cells");
      }

      const std::optional<cm_matrix::ObjectEntry> object = cm_matrix::findObject(cell->object);
      if (!object.has_value())
      {
        continue;
      }
      const std::optional<std::string> notApplicable = object->applicability(*cell);
      if (entry.status == CellStatus::kNotApplicable && !notApplicable.has_value())
      {
        problems.push_back(where + ": the table says na, the object file says the cell exists");
      }
      if (entry.status == CellStatus::kNotApplicable && notApplicable.has_value() && *notApplicable != entry.reason)
      {
        problems.push_back(where + ": the na reason differs from the object file's (\"" + *notApplicable + "\")");
      }
      if ((entry.status == CellStatus::kPass || entry.status == CellStatus::kPrefix) && notApplicable.has_value())
      {
        problems.push_back(where + ": the table says " + statusName(entry.status) + ", the object file says na (\"" + *notApplicable + "\")");
      }
    }
  }

  for (const Cell &cell : cm_matrix::allCells())
  {
    if (seen.find(cell.id()) == seen.end())
    {
      problems.push_back(cell.id() + ": missing from every table");
    }
  }

  return problems;
}

auto runAndReport(const Cell &cell) -> std::vector<std::string>
{
  const cm_matrix::CellOutcome outcome = cm_matrix::runCell(cell);
  return cm_matrix::reportCell(cell, outcome);
}

}  // namespace

TEST_CASE("teardown matrix: every cell of the plan is listed exactly once", "[concurrency][cm][cm-matrix][CM-N-701]")
{
  std::vector<CellTable> tables;
  REQUIRE_NOTHROW(tables = cm_matrix::loadAllTables());

  const std::vector<std::string> problems = tableProblems(tables);
  for (const std::string &problem : problems)
  {
    FAIL_CHECK(problem);
  }

  std::size_t listed = 0;
  for (const CellTable &table : tables)
  {
    listed += table.entries.size();
  }
  CHECK(listed == cm_matrix::allCells().size());
  CHECK(problems.empty());
}

TEST_CASE("teardown matrix: the cells that pass today still pass", "[concurrency][cm][cm-matrix][CM-P-701]")
{
  std::vector<CellTable> tables;
  REQUIRE_NOTHROW(tables = cm_matrix::loadAllTables());

  std::size_t ran = 0;
  for (const CellTable &table : tables)
  {
    for (const TableEntry &entry : table.entries)
    {
      if (entry.status != CellStatus::kPass)
      {
        continue;
      }
      const std::optional<Cell> cell = cm_matrix::parseCellId(entry.id);
      REQUIRE(cell.has_value());
      ++ran;
      for (const std::string &failure : runAndReport(*cell))
      {
        FAIL_CHECK(entry.id + ": " + failure);
      }
    }
  }

  std::cout << "teardown matrix: ran " << ran << " pass cells\n";
  REQUIRE(ran > 0);
}

TEST_CASE("teardown matrix: one cell", "[.][cm-matrix-cell]")
{
  const char *const requested = std::getenv("MCP_CM_MATRIX_CELL");  // NOLINT(concurrency-mt-unsafe): read before the cell starts a thread
  REQUIRE(requested != nullptr);
  const std::optional<Cell> cell = cm_matrix::parseCellId(requested);
  INFO("MCP_CM_MATRIX_CELL=" << requested);
  REQUIRE(cell.has_value());

  std::vector<CellTable> tables;
  REQUIRE_NOTHROW(tables = cm_matrix::loadAllTables());
  for (const CellTable &table : tables)
  {
    for (const TableEntry &entry : table.entries)
    {
      if (entry.id == requested)
      {
        std::cout << "CM-MATRIX-STATUS " << entry.id << " " << statusName(entry.status) << " (" << table.file << ")\n";
      }
    }
  }

  for (const std::string &failure : runAndReport(*cell))
  {
    FAIL_CHECK(failure);
  }
}

TEST_CASE("teardown matrix: no cell is left to do", "[concurrency][cm][cm-matrix][CM-P-702]")
{
  std::vector<CellTable> tables;
  REQUIRE_NOTHROW(tables = cm_matrix::loadAllTables());

  std::map<std::string, std::map<std::string, std::size_t>> counts;
  std::size_t open = 0;
  for (const CellTable &table : tables)
  {
    for (const TableEntry &entry : table.entries)
    {
      const std::optional<Cell> cell = cm_matrix::parseCellId(entry.id);
      const std::string object = cell.has_value() ? cell->object : std::string("?");
      ++counts[object][statusName(entry.status)];
      if (entry.status == CellStatus::kPrefix || entry.status == CellStatus::kUnimplemented)
      {
        std::cout << "CM-MATRIX-OPEN " << entry.id << " " << statusName(entry.status) << ": " << (entry.observed.empty() ? entry.reason : entry.observed) << '\n';
        ++open;
      }
    }
  }

  for (const auto &[object, byStatus] : counts)
  {
    std::cout << "CM-MATRIX-COUNT " << object;
    for (const auto &[status, count] : byStatus)
    {
      std::cout << " " << status << "=" << count;
    }
    std::cout << '\n';
  }

  CHECK(counts.size() == cm_matrix::kObjects.size());
  REQUIRE(open == 0U);
}
