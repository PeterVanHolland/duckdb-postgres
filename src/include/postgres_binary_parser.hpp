//===----------------------------------------------------------------------===//
//                         DuckDB
//
// postgres_binary_parser.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/types/interval.hpp"
#include "postgres_conversion.hpp"
#include "postgres_utils.hpp"

namespace duckdb {

class PostgresBinaryParser {
public:
	PostgresBinaryParser(vector<LogicalType> types, vector<PostgresType> postgres_types, PostgresTypeConfig type_config,
	                     bool reads_file = false);

	void SetBuffer(data_ptr_t buf, idx_t len);
	//! Decode rows from the buffer into output until it is full or the buffer runs out;
	//! returns true if output is full. Only the chunk's count is updated, not its vectors'
	//! sizes: the caller must call output.SetChildCardinality(output.size()) once it is
	//! done filling the chunk.
	bool ReadChunk(DataChunk &output, const vector<column_t> &column_ids);
	void CheckHeader();
	void ParseValue(const LogicalType &type, const PostgresType &postgres_type, int32_t value_len, Vector &out_vec,
	                idx_t output_offset);

private:
	bool Ready() {
		return buffer_ptr != nullptr && buffer_ptr < end;
	}

	bool OutOfBuffer() {
		return buffer_ptr >= end;
	}

private:
	data_ptr_t buffer_ptr = nullptr;
	data_ptr_t end = nullptr;

	vector<LogicalType> types;
	vector<PostgresType> postgres_types;
	PostgresTypeConfig type_config;
	//! Whether the values are read from a file, whose types are declared and not loaded from Postgres
	bool reads_file;
	//! The type OID that was last accepted for a field of a composite type
	reference_map_t<const PostgresType, uint32_t> accepted_field_oids;

private:
	template <class T>
	inline T ReadIntegerUnchecked() {
		T val = Load<T>(buffer_ptr);
		if (sizeof(T) == sizeof(uint8_t)) {
			// no need to flip single byte
		} else if (sizeof(T) == sizeof(uint16_t)) {
			val = ntohs(val);
		} else if (sizeof(T) == sizeof(uint32_t)) {
			val = ntohl(val);
		} else if (sizeof(T) == sizeof(uint64_t)) {
			val = ntohll(val);
		} else {
			D_ASSERT(0);
		}
		buffer_ptr += sizeof(T);
		return val;
	}

	//! Defined out of line so the bounds checks that call it stay small enough to inline
	[[noreturn]] static void ThrowOutOfBuffer(const char *function_name);

	template <class T>
	inline T ReadInteger() {
		if (buffer_ptr + sizeof(T) > end) {
			ThrowOutOfBuffer("ReadInteger");
		}
		return ReadIntegerUnchecked<T>();
	}

	inline bool ReadBoolean() {
		auto i = ReadInteger<uint8_t>();
		return i > 0;
	}

	inline float ReadFloat() {
		auto i = ReadInteger<uint32_t>();
		return *reinterpret_cast<float *>(&i);
	}

	inline double ReadDouble() {
		auto i = ReadInteger<uint64_t>();
		return *reinterpret_cast<double *>(&i);
	}

	inline date_t ReadDate() {
		auto jd = ReadInteger<uint32_t>();
		if (jd == POSTGRES_DATE_INF) {
			return date_t::infinity();
		}
		if (jd == POSTGRES_DATE_NINF) {
			return date_t::ninfinity();
		}
		return date_t(jd + POSTGRES_EPOCH_JDATE - DUCKDB_EPOCH_DATE); // magic!
	}

	inline dtime_t ReadTime() {
		return dtime_t(ReadInteger<uint64_t>());
	}

	inline dtime_tz_t ReadTimeTZ() {
		auto usec = ReadInteger<uint64_t>();
		auto tzoffset = ReadInteger<int32_t>();
		return dtime_tz_t(dtime_t(usec), -tzoffset);
	}

	inline timestamp_t ReadTimestamp() {
		auto usec = ReadInteger<uint64_t>();
		if (usec == POSTGRES_INFINITY) {
			return timestamp_t::infinity();
		}
		if (usec == POSTGRES_NINFINITY) {
			return timestamp_t::ninfinity();
		}
		int64_t timestamp_usec;
		if (!TryAddOperator::Operation(static_cast<int64_t>(usec),
		                               static_cast<int64_t>(POSTGRES_EPOCH_TS - DUCKDB_EPOCH_TS), timestamp_usec)) {
			throw ConversionException("timestamp out of range");
		}
		auto timestamp = timestamp_t(timestamp_usec);
		if (!timestamp.IsFinite()) {
			throw ConversionException("timestamp out of range");
		}
		return timestamp;
	}

	inline interval_t ReadInterval() {
		interval_t res;
		res.micros = ReadInteger<uint64_t>();
		res.days = ReadInteger<uint32_t>();
		res.months = ReadInteger<uint32_t>();
		// PostgreSQL 17 holds infinity as the largest and -infinity as the smallest value of all three fields
		if (res.months == NumericLimits<int32_t>::Maximum() && res.days == NumericLimits<int32_t>::Maximum() &&
		    res.micros == NumericLimits<int64_t>::Maximum()) {
			throw InvalidInputException("Unsupported INTERVAL value: infinity");
		}
		if (res.months == NumericLimits<int32_t>::Minimum() && res.days == NumericLimits<int32_t>::Minimum() &&
		    res.micros == NumericLimits<int64_t>::Minimum()) {
			throw InvalidInputException("Unsupported INTERVAL value: -infinity");
		}
		return res;
	}

	inline hugeint_t ReadUUID() {
		hugeint_t res;
		auto upper = ReadInteger<uint64_t>();
		res.upper = upper ^ (int64_t(1) << 63);
		res.lower = ReadInteger<uint64_t>();
		return res;
	}

	const char *ReadString(idx_t string_length) {
		if (buffer_ptr + string_length > end) {
			ThrowOutOfBuffer("ReadString");
		}
		auto result = const_char_ptr_cast(buffer_ptr);
		buffer_ptr += string_length;
		return result;
	}

	PostgresDecimalConfig ReadDecimalConfig();
	PostgresDecimal<double> ReadDecimalAsDouble();

	static PostgresDecimalKind NonFiniteDecimalKindFromSign(uint16_t dec_sign);

	static string NonFiniteDecimalKindToString(PostgresDecimalKind kind);

	//! Defined out of line so the checks that call them stay small enough to inline
	[[noreturn]] static void ThrowNumericDigits(int32_t digits, const LogicalType &type);
	[[noreturn]] static void ThrowNumericScale(uint16_t scale, const LogicalType &type);
	[[noreturn]] static void ThrowNumericType(const LogicalType &type);

	//! Reads a NUMERIC as the number it is at the scale of the DECIMAL type, whatever its own scale is
	template <class T, class OP = DecimalConversionInteger>
	PostgresDecimal<T> ReadDecimal(const LogicalType &type) {
		auto config = ReadDecimalConfig();

		// we do not support non-finite numerics, need to return NULL or throw
		if (config.sign == NUMERIC_NAN || config.sign == NUMERIC_PINF || config.sign == NUMERIC_NINF) {
			PostgresDecimalKind kind = NonFiniteDecimalKindFromSign(config.sign);
			return PostgresDecimal<T>(kind);
		}

		int32_t width = DecimalType::GetWidth(type);
		int32_t scale = DecimalType::GetScale(type);
		if (scale > width) {
			// the type of a NUMERIC whose scale is negative or above its precision, DuckDB has no such DECIMAL
			ThrowNumericType(type);
		}
		T result = 0;
		// a digit holds DEC_DIGITS decimal digits, the first one the highest
		for (int32_t i = 0; i < config.ndigits; i++) {
			auto digit = ReadInteger<uint16_t>();
			if (digit >= NBASE) {
				throw InvalidInputException("Invalid Postgres numeric digit: %d", digit);
			}
			if (digit == 0) {
				continue;
			}
			// the power of ten of the lowest decimal digit of this digit, at the scale of the type
			auto power = (int32_t(config.weight) - i) * DEC_DIGITS + scale;
			if (power >= 0) {
				auto decimal_digits = digit >= 1000 ? 4 : digit >= 100 ? 3 : digit >= 10 ? 2 : 1;
				if (power + decimal_digits > width) {
					ThrowNumericDigits(power + decimal_digits - scale, type);
				}
				result += T(digit) * T(OP::GetPowerOfTen(power));
			} else {
				// the decimal digits behind the scale of the type have to be zero
				if (power <= -DEC_DIGITS) {
					ThrowNumericScale(config.scale, type);
				}
				auto divisor = uint16_t(DecimalConversionInteger::GetPowerOfTen(-power));
				if (digit % divisor != 0) {
					ThrowNumericScale(config.scale, type);
				}
				result += T(digit / divisor);
			}
		}
		return PostgresDecimal<T>(config.is_negative ? -result : result);
	}

	void ReadGeometry(const LogicalType &type, const PostgresType &postgres_type, Vector &out_vec, idx_t output_offset);

	void ReadArray(const LogicalType &type, const PostgresType &postgres_type, Vector &out_vec, idx_t output_offset,
	               uint32_t current_count, uint32_t dimensions[], uint32_t ndim);

	void ReadValue(const LogicalType &type, const PostgresType &postgres_type, Vector &out_vec, idx_t output_offset);
	void CheckFieldOid(uint32_t value_oid, const LogicalType &type, const PostgresType &postgres_type, idx_t field);

	bool CheckDecimalKindSetNull(Vector &out_vec, idx_t output_offset, PostgresDecimalKind dec_kind);
};

} // namespace duckdb
