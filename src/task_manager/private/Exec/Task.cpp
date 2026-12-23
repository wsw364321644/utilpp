#include <Exec/Task.h>

#include <LoggerHelper.h>

#include <exception>
#include <string>

namespace utilpp
{
    namespace detail
    {

        // Spawn/SpawnInto error policy: rethrow here only to classify and log; never
        // terminate the process. Context must be static storage (runs detached).
        void ReportTaskException(const std::exception_ptr& E, const char* Context) noexcept
        {
            const char* Ctx = (Context != nullptr && Context[0] != '\0') ? Context : "<anonymous>";

            if (E == nullptr)
            {
                SIMPLELOG_LOGGER_ERROR("exec", "Task failed at [{}]: non-exception error value", Ctx);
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
        }
    }
}
