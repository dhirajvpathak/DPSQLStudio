#include "../Formatters.h"
#include <cassert>
#include <iostream>
int main() {
  for(auto lang : {fmt::Lang::Sql,fmt::Lang::PlSql,fmt::Lang::Json,fmt::Lang::Xml}) {
    const char* input = lang==fmt::Lang::Json ? R"({"x":1})" : lang==fmt::Lang::Xml ? "<a>1</a>" : "select 1 from dual;";
    assert(!fmt::formatCode(input,lang).empty());
  }
  std::cout << "Formatter smoke test passed\n";
}
