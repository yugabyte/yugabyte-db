// Copyright (c) YugabyteDB, Inc.

import { Component, Suspense, lazy } from 'react';
import { YBLoadingCircleIcon } from '../../components/common/indicators';
// import { TaskDetailContainer } from '../../components/tasks';

const TaskDetailContainer = lazy(
  () => import('../../components/tasks/TaskDetail/TaskDetailContainer')
);

export default class TaskDetail extends Component {
  render() {
    return (
      <div>
        <Suspense fallback={YBLoadingCircleIcon}>
          {/* The container loads its task on mount only, so another task needs a new instance. */}
          <TaskDetailContainer key={this.props.params.taskUUID} />
        </Suspense>
      </div>
    );
  }
}
