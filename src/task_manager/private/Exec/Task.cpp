#include <Exec/Task.h>

#include <LoggerHelper.h>

#include <exception>
#include <string>

namespace utilpp
{
    namespace detail
    {
        // ---------------------------------------------------------------------
        // Exception reporting -> simple_logger.
        //
        // Implementation of the upon_error hook set by WithErrorPolicy in Task.h.
        // Lives in .cpp so the log dependency (simple_logger is PRIVATE to
        // task_manager) is not leaked into public headers. noexcept: the reporting
        // path must not throw again, which would mask the original exception.
        // ---------------------------------------------------------------------
        void ReportTaskException(const std::exception_ptr& E, const char* Context) noexcept
        {
            const char* Ctx = (Context != nullptr && Context[0] != '\0') ? Context : "<anonymous>";

            // Null E means a non-exception error (custom error value); log context only.
            if (E == nullptr)
            {
                SIMPLELOG_LOGGER_ERROR("exec", "Task failed at [{}]: non-exception error value", Ctx);
                RT().Diag().RecordFailed();
                return;
            }

            try
            {
                std::rethrow_exception(E);
            }
            catch (const std::exception& Ex)
            {
                SIMPLELOG_LOGGER_ERROR("exec", "Task threw at [{}]: {}", Ctx, Ex.what());
            }
            catch (...)
            {
                SIMPLELOG_LOGGER_ERROR("exec", "Task threw at [{}]: unknown exception", Ctx);
            }

            RT().Diag().RecordFailed();
        }
    }  // namespace detail
}  // namespace utilpp
