import { fetchTaskProgress } from '../../../../../actions/xClusterReplication';

const TASK_POLL_INTERVAL_MS = 1000;
const TASK_POLL_LIMIT = 300;
// TaskInfo.State values a task stays in once it has ended.
const TASK_END_STATES = ['Success', 'Failure', 'Aborted'];

/**
 * Resolves with the task's end state, or undefined if it is still running when polling gives up.
 * A failed progress fetch is polled again rather than ending the wait.
 */
export const waitForTaskEnd = async (taskUUID: string): Promise<string | undefined> => {
  for (let attempt = 0; attempt < TASK_POLL_LIMIT; attempt++) {
    try {
      const { status } = (await fetchTaskProgress(taskUUID)).data;
      if (TASK_END_STATES.includes(status)) {
        return status;
      }
    } catch {
      // Polled again below.
    }
    await new Promise((resolve) => setTimeout(resolve, TASK_POLL_INTERVAL_MS));
  }
  return undefined;
};
