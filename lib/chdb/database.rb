# frozen_string_literal: true

begin
  RUBY_VERSION =~ /(\d+\.\d+)/
  require "chdb/#{Regexp.last_match(1)}/chdb_native"
rescue LoadError
  require 'chdb/chdb_native'
end
require 'chdb/data_path'
require 'chdb/scalar_function'
require 'chdb/statement'

module ChDB
  # Represents a database connection and provides methods to interact with the database.
  class Database # rubocop:disable Metrics/ClassLength
    class << self
      @@instance = nil # rubocop:disable Style/ClassVars

      # Without block works exactly as new.
      # With block, like new closes the database at the end, but unlike new
      # returns the result of the block instead of the database instance.
      def open(*args)
        database = new(*args)

        if block_given?
          begin
            yield database
          ensure
            database.close
          end
        else
          database
        end
      end
    end

    # A boolean that indicates whether rows in result sets should be returned
    # as hashes or not. By default, rows are returned as arrays.
    attr_accessor :results_as_hash, :conn

    def initialize(file, options = {}) # rubocop:disable Metrics/MethodLength
      raise InternalException, 'Existing database instance is not closed' if @@instance

      file = file.to_path if file.respond_to? :to_path

      @data_path = DataPath.new(file, options)
      @results_as_hash = @data_path.query_params['results_as_hash'] || false
      @readonly = @data_path.mode & Constants::Open::READONLY != 0

      argv = @data_path.generate_arguments
      @conn = ChDB::Connection.new(argv.size, argv)
      @closed = false

      @@instance = self # rubocop:disable Style/ClassVars

      return unless block_given?

      begin
        yield self
      ensure
        close
      end
    end

    def close
      return if defined?(@closed) && @closed

      # The connection first: Windows does not delete the files it has open.
      @conn.close if @conn.respond_to?(:close)
      @data_path.close if @data_path.respond_to?(:close)
      @closed = true

      @@instance = nil # rubocop:disable Style/ClassVars
    end

    def closed?
      defined?(@closed) && @closed
    end

    def prepare(sql)
      stmt = ChDB::Statement.new(self, sql)
      return stmt unless block_given?

      yield stmt
    end

    def execute(sql, bind_vars = [], &block)
      prepare(sql) do |stmt|
        result = stmt.execute(bind_vars)

        if block
          result.each(&block)
        else
          result.to_a.freeze
        end
      end
    end

    def execute2(sql, *bind_vars, &block) # rubocop:disable Metrics/MethodLength
      prepare(sql) do |stmt|
        result = stmt.execute(*bind_vars)
        stmt.parse

        if block
          yield stmt.columns
          result.each(&block)
        else
          return result.each_with_object([stmt.columns]) do |row, arr|
                   arr << row
                 end
        end
      end
    end

    def query(sql, bind_vars = [])
      result = prepare(sql).execute(bind_vars)
      if block_given?
        yield result
      else
        result
      end
    end

    def query_with_format(sql, format = 'CSV', bind_vars = [])
      result = prepare(sql).execute_with_format(bind_vars, format)
      if block_given?
        yield result
      else
        result
      end
    end

    def send_query(sql, format = 'CSV', bind_vars = [], &block)
      prepare(sql) do |stmt|
        result = stmt.send_query(bind_vars, format)

        if block
          result.each(&block)
        else
          result
        end
      end
    end

    def get_first_row(sql, *bind_vars)
      execute(sql, *bind_vars).first
    end

    def get_first_value(sql, *bind_vars)
      query(sql, bind_vars) do |rs|
        if (row = rs.next)
          return @results_as_hash ? row[rs.columns[0]] : row[0]
        end
      end
      nil
    end

    # Registers a Ruby block as a scalar function that SQL can call, either a
    # ChDB::ScalarFunction or the arguments of ChDB::ScalarFunction.create:
    #
    #   db.register_scalar_function(name: :plus_one, return_type: 'Int64', parameter_type: 'Int64') { |x| x + 1 }
    #
    # The function is process-wide: every connection can call it, and it stays
    # registered after the database is closed, until drop_scalar_function. The
    # name must not be taken by a built-in or another user-defined function.
    # Needs chDB v26.11.2-rc.3 or later.
    def register_scalar_function(scalar_function = nil, **kwargs, &block)
      check_scalar_function_arguments(scalar_function, kwargs, block)
      raise InvalidArgumentException, 'register_scalar_function called on a closed database' if closed?

      function = scalar_function || ScalarFunction.create(**kwargs, &block)
      @conn.create_scalar_function(function.send(:registration))
      self
    end

    # Unregisters a function registered with register_scalar_function. A query
    # that already uses it finishes with it. Works on a closed database too,
    # since the function outlives it.
    def drop_scalar_function(name)
      ChDB::Connection.drop_scalar_function(name.to_s)
      self
    end

    # Returns +true+ if the database has been open in readonly mode
    # A helper to check before performing any operation
    def readonly?
      @readonly
    end

    def check_scalar_function_arguments(scalar_function, kwargs, block)
      return unless scalar_function
      raise ArgumentError, 'Cannot pass both ScalarFunction object and keyword arguments' if kwargs.any?
      raise ArgumentError, 'Cannot pass both ScalarFunction object and block' if block
      return if scalar_function.is_a?(ScalarFunction)

      raise TypeError, "#{scalar_function.class} is not a ChDB::ScalarFunction"
    end
    private :check_scalar_function_arguments

    # Given a statement, return a result set.
    # This is not intended for general consumption
    # :nodoc:
    def build_result_set(stmt)
      if results_as_hash
        HashResultSet.new(self, stmt)
      else
        ResultSet.new(self, stmt)
      end
    end
  end
end
