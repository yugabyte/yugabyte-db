// Copyright (c) YugabyteDB, Inc.

import { Component } from 'react';
import { Navbar } from 'react-bootstrap';
import { Link } from 'react-router';
import { getPromiseState } from '../../../utils/PromiseUtils';
import { isNotHidden } from '../../../utils/LayoutUtils';
import { clearCredentials } from '../../../routes';
import { GlobalMenus } from '../../../redesign/features/global-header/GlobalMenus';
import './stylesheets/TopNavBar.scss';
import YBLogo from '../YBLogo/YBLogo';

export default class TopNavBar extends Component {
  handleLogout = () => {
    clearCredentials();
    sessionStorage.clear();
    this.props.logoutProfile();
  };

  render() {
    const {
      customer: { currentCustomer }
    } = this.props;
    const isCustomerLoaded = getPromiseState(currentCustomer).isSuccess();

    return (
      <Navbar fixedTop>
        {isCustomerLoaded && isNotHidden(currentCustomer.data.features, 'menu.sidebar') && (
          <Navbar.Header>
            <Link to="/" className="left_col text-center">
              <YBLogo />
            </Link>
          </Navbar.Header>
        )}
        <div className="flex-grow"></div>
        {isCustomerLoaded && isNotHidden(currentCustomer.data.features, 'main.dropdown') && (
          <GlobalMenus features={currentCustomer.data.features} onLogout={this.handleLogout} />
        )}
      </Navbar>
    );
  }
}
