#include <cstdlib>
#include <mutex>
#include <signal.h>

#include "PiPedalModel.hpp"
#include "common/logging.h"
#include "pitar.h"

int main()
{
    using namespace pitar;

    int pipedald_stop_code = std::system("sudo systemctl stop pipedald.service");
    if (pipedald_stop_code == 0)
    {
        logging::debug("Stopped service pipedald.service");
        int pipedaladmind_stop_code = std::system("sudo systemctl stop pipedaladmind.service");
        if (pipedaladmind_stop_code == 0)
            logging::debug("Stopped service pipedaladmind.service");
        else
            logging::debug("Failed to stop service pipedaladmind.service");
    }
    else
        logging::debug("Failed to stop service pipedald.service");

    sigset_t sigSet;
    sigemptyset(&sigSet);
    sigaddset(&sigSet, SIGINT);
    sigaddset(&sigSet, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigSet, nullptr); // BEFORE start so spawned threads inherit sigmask

    std::recursive_mutex pipedal_mtx;
    pipedal::PiPedalModel model;
    pitar::start(model, pipedal_mtx);

    int sig = 0;
    sigwait(&sigSet, &sig); // park here
    pitar::close();

    logging::debug("Restarting PiPedal services");
    int pipedald_start_code = std::system("sudo systemctl start pipedald.service");
    if (pipedald_start_code == 0)
    {
        logging::debug("Restarted service pipedald.service");
        int pipedaladmind_start_code = std::system("sudo systemctl start pipedaladmind.service");
        if (pipedaladmind_start_code == 0)
            logging::debug("Restarted service pipedaladmind.service");
        else
            logging::debug("Failed to restart service pipedaladmind.service");
    }
    else
        logging::debug("Failed to restart service pipedald.service");

    return 0;
}
