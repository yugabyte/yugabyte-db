import { render, screen } from '@testing-library/react';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import axios from 'axios';
import { beforeEach, describe, expect, it, vi } from 'vitest';

import { setSuccessState } from '../../../utils/PromiseUtils';
import UniverseConnectModal from './UniverseConnectModal';

vi.mock('axios');

const renderModal = (userIntent) => {
  const state = {
    customer: { currentCustomer: { data: { features: {} } } },
    modal: { showModal: true, visibleModal: 'UniverseConnectModal' },
    universe: setSuccessState({}, 'currentUniverse', {
      universeUUID: 'universe-1',
      universeDetails: {
        communicationPorts: { ysqlServerRpcPort: 5433 },
        clusters: [
          {
            clusterType: 'PRIMARY',
            userIntent: { providerType: 'aws', enableYSQL: true, ...userIntent }
          }
        ]
      }
    })
  };
  render(
    <Provider store={createStore(() => state)}>
      <UniverseConnectModal />
    </Provider>
  );
};

const smartDriverRow = async () => (await screen.findByText('JDBC Smart Driver')).closest('tr');

describe('UniverseConnectModal smart driver connection string', () => {
  beforeEach(() => {
    axios.get.mockResolvedValue({ data: '192.0.2.1:5433,192.0.2.2:5433' });
  });

  it('enables load balancing on a VM universe and links to the smart driver FAQ', async () => {
    renderModal({});

    expect(
      await screen.findByText(
        /jdbc:yugabytedb:\/\/192\.0\.2\.1:5433\/yugabyte\?load-balance=true \(/
      )
    ).toBeInTheDocument();
    expect(screen.getByRole('link', { name: 'find out more' })).toHaveAttribute(
      'href',
      'https://docs.yugabyte.com/stable/faq/smart-drivers-faq/'
    );
  });

  it('requires TLS when client-to-node encryption is on', async () => {
    renderModal({ enableClientToNodeEncrypt: true });

    expect(
      await screen.findByText(
        /jdbc:yugabytedb:\/\/192\.0\.2\.1:5433\/yugabyte\?load-balance=true&sslmode=require \(/
      )
    ).toBeInTheDocument();
  });

  it('does not ask for TLS when only node-to-node encryption is on', async () => {
    renderModal({ enableNodeToNodeEncrypt: true });

    await screen.findByText(/jdbc:yugabytedb:\/\/192\.0\.2\.1:5433/);
    expect(screen.queryByText(/sslmode=require/)).not.toBeInTheDocument();
  });

  it('leaves load balancing off on a Kubernetes universe', async () => {
    renderModal({ providerType: 'kubernetes', enableClientToNodeEncrypt: true });

    expect(await smartDriverRow()).toHaveTextContent(
      'jdbc:yugabytedb://192.0.2.1:5433/yugabyte?sslmode=require (find out more)'
    );
  });

  it('is hidden when YSQL is disabled', async () => {
    renderModal({ enableYSQL: false, enableYCQL: true });

    await screen.findByText('YCQL Shell');
    expect(screen.queryByText('JDBC Smart Driver')).not.toBeInTheDocument();
  });
});
