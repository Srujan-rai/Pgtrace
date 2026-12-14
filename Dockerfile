FROM postgres:16

COPY . /src
RUN apt-get -o Acquire::Retries=5 update \
 && apt-get -o Acquire::Retries=5 -o Acquire::http::Timeout=30 install -y --no-install-recommends build-essential postgresql-server-dev-16 \
 && make -C /src clean install \
 && apt-get purge -y --auto-remove build-essential postgresql-server-dev-16 \
 && rm -rf /var/lib/apt/lists/* /src

COPY docker/initdb/pgtrace.sql /docker-entrypoint-initdb.d/pgtrace.sql

CMD ["postgres", "-c", "shared_preload_libraries=pgtrace"]
