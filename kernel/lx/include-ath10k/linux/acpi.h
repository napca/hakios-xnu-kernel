#pragma once
/* No ACPI namespace is exposed by the platform. */
#define ACPI_HANDLE(d) NULL
#define ACPI_TYPE_PACKAGE 4
#define ACPI_TYPE_INTEGER 1
#define ACPI_ALLOCATE_BUFFER ((size_t)-1)
#define ACPI_FAILURE(s) ((s) != 0)
typedef void *acpi_handle;
typedef char *acpi_string;
typedef int acpi_status;
union acpi_object {
 unsigned type;
 struct { unsigned type; unsigned count; union acpi_object *elements; } package;
 struct { unsigned type; u64 value; } integer;
};
struct acpi_buffer { size_t length; void *pointer; };
static inline int acpi_get_handle(acpi_handle p, acpi_string n, acpi_handle *out) { return -ENOENT; }
static inline int acpi_evaluate_object(acpi_handle h, const char *n, void *args, struct acpi_buffer *out) { return -ENOENT; }
