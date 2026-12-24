#include "storage/postgres_type_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/type_visitor.hpp"

namespace duckdb {

PostgresTypeEntry::PostgresTypeEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTypeInfo &info,
                                     PostgresType postgres_type_p)
    : TypeCatalogEntry(catalog, schema, info), postgres_type(std::move(postgres_type_p)) {
}

unique_ptr<CreateInfo> PostgresTypeEntry::GetInfo() const {
	auto result = TypeCatalogEntry::GetInfo();
	auto &info = result->Cast<CreateTypeInfo>();
	// an alias names a type of the attached database, a statement needs the definition
	info.type = TypeVisitor::VisitReplace(info.type, [](const LogicalType &type) {
		auto is_named = type.id() == LogicalTypeId::STRUCT || type.id() == LogicalTypeId::ENUM;
		return is_named ? type.WithAlias("") : type;
	});
	// the definition names no other type
	info.dependencies = LogicalDependencyList();
	return result;
}

} // namespace duckdb
