# syntax=docker/dockerfile:1.3-labs
ARG BASE_IMAGE=docker.io/library/almalinux:8
# Use following command to create almalinux based image
# docker build --build-arg BASE_IMAGE=docker.io/library/almalinux:8
# Use following command to create UBI-8 based docker image
# docker build --build-arg BASE_IMAGE=registry.access.redhat.com/ubi8/ubi

FROM $BASE_IMAGE as stage1

ENV YB_HOME=/home/yugabyte
WORKDIR $YB_HOME

COPY packages/yugabyte*.tar.gz /tmp/

RUN <<EOF
#!/usr/bin/env bash
set -ex
dnf install -y file
tar -xvf /tmp/yugabyte*$(uname -m)*.tar.gz --strip 1
rm -rf /tmp/yuabyte*
for a in $(find . -exec file {} \; | grep -i elf | cut -f1 -d:); do
  strip --strip-unneeded $a || true
done
EOF

RUN tar -xvf share/ybc-*.tar.gz \
    && rm -rf ybc-*/conf/

FROM $BASE_IMAGE as stage2
ARG BASE_IMAGE
ARG VERSION=Development
ARG RELEASE=Unknown
ARG USER=root
ARG YBC_VERSION=Unknown

LABEL name="YugabyteDB" \
    maintainer="YugaByte" \
    vendor="YugabyteDB, Inc" \
    release=$RELEASE \
    version=$VERSION \
    summary="YugabytDB Image" \
    description="YugabyteDB is a free and open-source, distributed, relational, NewSQL database \
        management system designed to handle large amounts of data spanning across multiple \
        availability zones and geographic regions while providing single-digit latency, \
        high availability, and no single point of failure."

ENV container=yugabyte-db
ENV YB_HOME=/home/yugabyte
ENV YB_MANAGED_DEVOPS_USE_PYTHON3=1
ENV YB_DEVOPS_USE_PYTHON3=1
WORKDIR $YB_HOME

# Create some yum aliases for use in this Dockerfile
ARG yum_install="yum install --disableplugin=subscription-manager -y"
ARG yum_upgrade="yum upgrade --disableplugin=subscription-manager -y"
ARG RF_HARDENED_BASE_PATTERN=ubi9-fips-rfcurated

# Add the almalinux8 package repo if we are building for ubi.
RUN <<EOF
  if [[ "$BASE_IMAGE" == "registry.access.redhat.com/ubi8"* ]]; then
    cat <<- "EOR" > /etc/yum.repos.d/almalinux8.repo
[almalinux8-appstream]
name=Almalinux8-appstream
baseurl=https://repo.almalinux.org/almalinux/8/AppStream/$basearch/os/
gpgcheck=1
enabled=1
gpgkey=https://repo.almalinux.org/almalinux/RPM-GPG-KEY-AlmaLinux-8

[almalinux8-baseos]
name=Almalinux8-baseos
baseurl=https://repo.almalinux.org/almalinux/8/BaseOS/$basearch/os/
gpgcheck=1
enabled=1
gpgkey=https://repo.almalinux.org/almalinux/RPM-GPG-KEY-AlmaLinux-8
EOR
  fi
EOF

# Ensure our base system is fully up to date
RUN set -x; \
  if [[ "$BASE_IMAGE" != *"$RF_HARDENED_BASE_PATTERN"* ]]; then \
    $yum_upgrade; \
  else \
    echo "Skipping yum upgrade for hardened base image: $BASE_IMAGE"; \
  fi \
  && rm -rf ~/.cache \
  && yum clean all && rm -rf /var/cache/yum

# Install required packages that are universal across RHEL versions
RUN set -x; \
    packages=( \
      bind-utils \
      diffutils \
      gettext \
      glibc-all-langpacks \
      glibc-langpack-en \
      glibc-locale-source \
      iotop \
      less \
      ncurses-compat-libs \
      ncurses-devel \
      net-tools \
      openssl \
      openssl-devel \
      pam \
      rsync \
      procps \
      sysstat \
      tcpdump \
      which \
      hostname \
    ); \
    if [[ "$BASE_IMAGE" != *"$RF_HARDENED_BASE_PATTERN"* ]]; then \
      packages+=(python3.11-devel python3.11-pip redhat-rpm-config); \
    fi; \
    $yum_install "${packages[@]}" \
    && if [[ "$BASE_IMAGE" != *"$RF_HARDENED_BASE_PATTERN"* ]]; then \
         alternatives --set python3 /usr/bin/python3.11; \
         alternatives --set python /usr/bin/python3.11; \
    fi \
    && python3 -m pip install --upgrade pip \
    && python3 -m pip install --upgrade lxml \
    && python3 -m pip install --upgrade s3cmd \
    && python3 -m pip install --upgrade psutil \
    && python3 -m pip install --upgrade watchdog \
    # Nothing uses pip after this point. The upgraded copy lands in /usr/local, where removing
    # the pip package below would leave it behind.
    && python3 -m pip uninstall -y pip \
    && if [[ "$BASE_IMAGE" == *"$RF_HARDENED_BASE_PATTERN"* ]]; then \
         yum remove --disableplugin=subscription-manager -y python3-pip; \
       else \
         rpm -e python3.11-pip; \
       fi \
    && rm -rf /usr/share/python3-wheels/pip-9.0.3-py2.py3-none-any.whl \
    && rm -rf ~/.cache \
    && yum clean all && rm -rf /var/cache/yum

RUN set -x; \
    languages=("en_US" "de_DE" "es_ES" "fr_FR" "it_IT" "ja_JP" \
               "ko_KR" "pl_PL" "ru_RU" "sv_SE" "tr_TR" "zh_CN"); \
    for lang in "${languages[@]}"; do \
      localedef --quiet --force --inputfile="${lang}" --charmap=UTF-8 "${lang}.UTF-8"; \
    done

RUN set -x; \
    if [[ "$BASE_IMAGE" == "registry.access.redhat.com/ubi"* || \
          "$BASE_IMAGE" == *"$RF_HARDENED_BASE_PATTERN"* ]]; then \
      useradd --home-dir $YB_HOME \
              --uid 10001 \
              --shell /sbin/nologin \
              --no-create-home \
              --no-user-group yugabyte; \
    fi

COPY --from=stage1 $YB_HOME $YB_HOME

# Create with correct permissions the openssl-config directory which will be used for fips
# credentials generated via post-install.sh
RUN mkdir -p $YB_HOME/openssl-config \
    && chown -R 10001:0 $YB_HOME/openssl-config \
    && chmod -R g=u $YB_HOME/openssl-config

RUN for a in ysqlsh ycqlsh yugabyted yb-admin yb-tsi-cli; do \
      ln -s /home/yugabyte/bin/$a /usr/local/bin/$a; \
    done

# In the normal EE flows, we expect /home/yugabyte/{master,tserver} to exist and have both links
# to all the components in the unpacked tar.gz, as well as an extra link to the log path for the
# respective server.
RUN export dirs=$(ls /home/yugabyte | grep -v "^ybc-") && \
    mkdir $YB_HOME/{master,tserver} && \
    # Link all YB pieces.
    for dir in $dirs; do ln -s $YB_HOME/$dir $YB_HOME/master/$dir; done && \
    for dir in $dirs; do ln -s $YB_HOME/$dir $YB_HOME/tserver/$dir; done && \
    # Link the logs.
    ln -s /mnt/disk0/yb-data/master/logs $YB_HOME/master/logs && \
    ln -s /mnt/disk0/yb-data/tserver/logs $YB_HOME/tserver/logs && \
    # Create and link the cores.
    mkdir -p /mnt/disk0/cores && ln -s /mnt/disk0/cores $YB_HOME/cores

RUN mkdir $YB_HOME/controller && \
    # Find ybc-* directory
    YBC_DIR=$(find "$YB_HOME" -maxdepth 1 -type d -name 'ybc-*'); \
    # Link bin directory
    ln -s ${YBC_DIR}/bin $YB_HOME/controller/bin && \
    # Link the logs
    ln -s /mnt/disk0/ybc-data/controller/logs $YB_HOME/controller/logs


RUN chown 10001:0 $YB_HOME \
    && chmod g=u $YB_HOME

# Copy licenses
ARG ghr_url=https://raw.githubusercontent.com/yugabyte/yugabyte-db/master
RUN mkdir /licenses && \
    curl ${ghr_url}/LICENSE.md -o /licenses/LICENSE.md && \
    curl ${ghr_url}/licenses/APACHE-LICENSE-2.0.txt -o /licenses/APACHE-LICENSE-2.0.txt && \
    curl ${ghr_url}/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt \
      -o /licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt


ARG TINI_VERSION=v0.19.0
RUN set -x; \
    [[ "$(uname -m)" == "aarch64" ]] && arch='arm64' || arch='amd64'; \
    curl -L -o /sbin/tini \
      https://github.com/krallin/tini/releases/download/${TINI_VERSION}/tini-${arch} \
    && chmod +x /sbin/tini \
    && curl -L -o /tmp/tini.sha256sum \
      https://github.com/krallin/tini/releases/download/${TINI_VERSION}/tini-${arch}.sha256sum \
    && egrep $(sha256sum /sbin/tini) /tmp/tini.sha256sum

# Remove repos for hardened images
RUN set -x; \
    if [[ "$BASE_IMAGE" == *"$RF_HARDENED_BASE_PATTERN"* ]]; then \
      rm -rf /etc/yum.repos.d/rf-*; \
    fi

FROM scratch
ARG VERSION=Development
ARG RELEASE=Unknown
ARG USER=root
ARG YBC_VERSION=Unknown

LABEL name="YugabyteDB" \
    maintainer="YugaByte" \
    vendor="YugabyteDB, Inc" \
    release=$RELEASE \
    version=$VERSION \
    summary="YugabytDB Image" \
    description="YugabyteDB is a free and open-source, distributed, relational, NewSQL database \
        management system designed to handle large amounts of data spanning across multiple \
        availability zones and geographic regions while providing single-digit latency, \
        high availability, and no single point of failure."

ENV container=yugabyte-db
ENV YB_HOME=/home/yugabyte
ENV YB_MANAGED_DEVOPS_USE_PYTHON3=1
ENV YB_DEVOPS_USE_PYTHON3=1
# libpq reads client TLS certs from ~/.yugabytedb, which the Helm chart mounts under /home/yugabyte.
# Without this, root gets /root and a UID with no passwd entry (such as OpenShift's) gets /.
ENV HOME=/home/yugabyte
WORKDIR $YB_HOME

COPY --from=stage2 / /

# Expose the required ports.
EXPOSE 7000 7100 7200 9000 9100 12000 11000 6379 9042 5433 10100 18018

# Required for Red Hat certification
USER ${USER}

# Create the data directories.
VOLUME ["/mnt/disk0", "/mnt/disk1"]

ENTRYPOINT ["/sbin/tini", "--"]
