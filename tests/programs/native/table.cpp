#include "table.h"
#include <map>
#include <stdexcept>
#include <string>
struct Table { std::map<std::string, int32_t> values; };
Table* tableCreate() { return new Table; }
void tableAdd(Table* table, const char* key, int32_t value) { table->values[key] += value; }
int32_t tableSum(const Table* table) {
    int32_t sum = 0;
    try {
        for (const auto& [key, value] : table->values) { sum += value; }
        throw std::runtime_error("caught");
    } catch (const std::exception&) { sum += 1000; }
    return sum;
}
void tableDestroy(Table* table) { delete table; }
