/*
Program: EECS 348 Assignment 8
Description: Refactored C++ object-oriented MySQL database application using the
             Facade design pattern (MySQLFacade) with a single sqlCommand
             interface. Connects to the KU EECS MySQL server, drops and
             recreates five relational tables (Course, Enrollment, Faculty,
             Offering, Student), loads initial data from five CSV files via
             batched multi-row INSERT statements, and runs 12 SQL queries with
             boxed console table output and row counts.
Inputs: 1) MySQL account password entered interactively via terminal (echo
           disabled so characters are hidden).
        2) Five local CSV files in the working directory: course.csv,
           enrollment.csv, faculty.csv, offering.csv, and student.csv.
Outputs: Formatted ASCII tables displaying query number, prompt description,
         column headers, aligned row values, and total row count for each of
         the 12 assignment queries, plus diagnostic messages on SQL or I/O
         errors.
Collaborators: Yabsira Tamirat (authored the original EECS 348 Assignment 7 C++
               source code modified for this assignment).
Other Sources: Anthropic Claude (https://claude.ai) - generated Assignment 8
               refactoring candidate selected as baseline;
               OpenAI ChatGPT (https://chatgpt.com) - generated second
               Assignment 8 comparison candidate;
               Google Gemini (https://gemini.google.com) - password masking
               pattern and date comparison from Assignment 7.
Author: Jagannath Sritinath Nair
Creation Date: December 10, 2026
Revisions: Modified Yabsira Tamirat's Assignment 7 code to:
           (1) configure DbConfig with MySQL account 348f26_j339s372;
           (2) encapsulate MySQL Connector/C++ behind MySQLFacade exposing
               only sqlCommand(std::string);
           (3) add null-safety checks (hasRows) to QueryResult and fix
               const-correctness on sqlCommand;
           (4) replace hardcoded table inserts with CsvLoader, parsing CSV
               headers dynamically, trimming whitespace, converting empty/NULL
               cells to SQL NULL, reformatting M/D/YYYY dates to YYYY-MM-DD,
               and batching rows into single multi-row INSERT commands;
           (5) update all schemas and 12 queries to target un-suffixed table
               names (Course, Enrollment, Faculty, Offering, Student).
Revised by: Jagannath Sritinath Nair
Revision Date: December 10, 2026
*/

// ===========================================================================
// Header Inclusions
// [Original from Yabsira Tamirat / Claude GenAI; modified by Jagannath Nair
//  to add <sstream> for batched SQL string construction]
// ===========================================================================
#include <mysql_driver.h>               // Declares MySQL_Driver singleton factory
#include <mysql_connection.h>           // Declares sql::Connection session handle
#include <cppconn/statement.h>          // Declares sql::Statement for executing SQL
#include <cppconn/resultset.h>          // Declares sql::ResultSet for reading query rows
#include <cppconn/resultset_metadata.h> // Declares ResultSetMetaData for column labels/counts
#include <cppconn/exception.h>          // Declares sql::SQLException for DB error handling

#include <termios.h> // POSIX terminal attributes used to disable echo during password entry
#include <unistd.h>  // POSIX STDIN_FILENO descriptor constant

#include <algorithm> // Provides std::max for dynamic column width calculation
#include <cctype>    // Provides std::toupper for case-insensitive NULL detection
#include <fstream>   // Provides std::ifstream for reading local CSV files
#include <iostream>  // Provides std::cout, std::cerr, and std::cin
#include <memory>    // Provides std::unique_ptr for RAII resource cleanup
#include <sstream>   // Provides std::ostringstream for efficient batched INSERT assembly
#include <stdexcept> // Provides std::runtime_error for CSV parsing exceptions
#include <string>    // Provides std::string
#include <utility>   // Provides std::move for transferring unique_ptr ownership
#include <vector>    // Provides std::vector for storing rows, headers, and queries

// ===========================================================================
// DbConfig: Stores connection parameters for the EECS MySQL server.
// [Modified by Jagannath Nair from Yabsira Tamirat's Assignment 7 struct to
//  use account 348f26_j339s372 and exclude hardcoded passwords]
// ===========================================================================
struct DbConfig
{
    std::string host = "tcp://mysql.eecs.ku.edu:3306"; // TCP endpoint for KU EECS MySQL host
    std::string user = "348f26_j339s372";              // Assigned MySQL login ID for EECS 348
    std::string database = "348f26_j339s372";          // Personal schema matching the login ID
};

// ===========================================================================
// PasswordPrompt: Reads the user's MySQL password without terminal echo.
// [Authored by Yabsira Tamirat based on Google Gemini suggestion; commented
//  in original words by Jagannath Nair]
// ===========================================================================
class PasswordPrompt
{
public:
    std::string ask() const
    {
        std::cout << "Enter MySQL password: " << std::flush; // Flush prompt immediately before reading

        termios oldSettings{};                                          // Struct to preserve original terminal flags
        bool isTerminal = (tcgetattr(STDIN_FILENO, &oldSettings) == 0); // Check whether stdin is an interactive TTY
        if (isTerminal)
        {
            termios hidden = oldSettings;                   // Duplicate current terminal configuration
            hidden.c_lflag &= ~static_cast<tcflag_t>(ECHO); // Clear the ECHO bit so keystrokes stay hidden
            tcsetattr(STDIN_FILENO, TCSANOW, &hidden);      // Apply updated terminal settings immediately
        }

        std::string password;             // Buffer to store entered password string
        std::getline(std::cin, password); // Read entire line up to newline character

        if (isTerminal)
        {
            tcsetattr(STDIN_FILENO, TCSANOW, &oldSettings); // Restore original terminal echo behavior
            std::cout << '\n';                              // Print newline since Enter key was not echoed
        }
        return password; // Return captured password to caller
    }
};

// ===========================================================================
// QueryResult: RAII wrapper binding a sql::Statement to its sql::ResultSet.
// Because C++ destroys members in reverse declaration order, rs_ is freed
// before stmt_, preventing dangling ResultSet pointers.
// [Authored by Yabsira Tamirat; improved by Jagannath Nair with hasRows()
//  and null-pointer guard in rows()]
// ===========================================================================
class QueryResult
{
public:
    QueryResult(std::unique_ptr<sql::Statement> stmt, std::unique_ptr<sql::ResultSet> rs)
        : stmt_(std::move(stmt)), rs_(std::move(rs)) {} // Take ownership of statement and optional result set

    bool hasRows() const { return rs_ != nullptr; } // True when command was a SELECT returning a ResultSet

    sql::ResultSet &rows() const
    {
        if (!rs_)                                                                    // Guard against calling rows() on DDL/DML commands
            throw std::logic_error("Attempted to read rows from a non-SELECT SQL command"); // Throw descriptive logic error
        return *rs_;                                                                 // Dereference valid ResultSet pointer
    }

private:
    std::unique_ptr<sql::Statement> stmt_; // Declared first so it outlives rs_ during destruction
    std::unique_ptr<sql::ResultSet> rs_;   // Declared second so it is destroyed before stmt_
};

// ===========================================================================
// MySQLFacade: Facade class encapsulating MySQL Connector/C++ subsystem
// details behind a single public method: sqlCommand(std::string).
// [Modified by Jagannath Nair based on Anthropic Claude's refactoring of
//  Yabsira Tamirat's Database class]
// ===========================================================================
class MySQLFacade
{
public:
    MySQLFacade(const DbConfig &cfg, const std::string &password)
    {
        sql::mysql::MySQL_Driver *driver = sql::mysql::get_mysql_driver_instance(); // Obtain Connector/C++ singleton driver
        conn_.reset(driver->connect(cfg.host, cfg.user, password));                 // Establish authenticated TCP connection
        conn_->setSchema(cfg.database);                                             // Select target database schema
    }

    ~MySQLFacade() = default; // Default destructor automatically closes conn_ via unique_ptr

    // Single public Facade method executing any DDL, DML, or SELECT SQL statement.
    QueryResult sqlCommand(std::string sql)
    {
        std::unique_ptr<sql::Statement> stmt(conn_->createStatement()); // Allocate statement on active connection
        std::unique_ptr<sql::ResultSet> rs;                             // Initialize empty ResultSet pointer
        if (stmt->execute(sql))                                         // Execute SQL; returns true if result set exists
            rs.reset(stmt->getResultSet());                             // Attach returned ResultSet to unique_ptr
        return QueryResult(std::move(stmt), std::move(rs));             // Bundle statement and result set in RAII wrapper
    }

private:
    std::unique_ptr<sql::Connection> conn_; // Encapsulated MySQL database connection
};

// ===========================================================================
// TablePrinter: Formats any sql::ResultSet into an aligned ASCII box table.
// [Authored by Claude GenAI in Assignment 7; retained and commented in
//  original words by Jagannath Nair]
// ===========================================================================
class TablePrinter
{
public:
    void print(sql::ResultSet &rs) const
    {
        sql::ResultSetMetaData *meta = rs.getMetaData();  // Retrieve column metadata owned by ResultSet
        const unsigned int cols = meta->getColumnCount(); // Total number of columns in result

        std::vector<std::string> headers; // Stores column header names
        std::vector<size_t> widths;       // Tracks max display width per column
        for (unsigned int c = 1; c <= cols; ++c)
        {
            headers.push_back(meta->getColumnLabel(c)); // Connector/C++ uses 1-based column indexing
            widths.push_back(headers.back().size());    // Initialize column width from header length
        }

        std::vector<std::vector<std::string>> rows; // 2D string grid holding all fetched rows
        while (rs.next())
        {
            std::vector<std::string> row; // Buffer for current row cells
            for (unsigned int c = 1; c <= cols; ++c)
            {
                std::string value = rs.isNull(c) ? "NULL" : std::string(rs.getString(c)); // Render SQL NULL as "NULL"
                widths[c - 1] = std::max(widths[c - 1], value.size());                    // Expand column width if value is wider
                row.push_back(value);                                                     // Append cell string to row
            }
            rows.push_back(row); // Store completed row
        }

        printBorder(widths);       // Render top horizontal border
        printRow(headers, widths); // Render column header row
        printBorder(widths);       // Render separator below headers
        for (const auto &row : rows)
            printRow(row, widths);                 // Render each formatted data row
        printBorder(widths);                       // Render bottom horizontal border
        std::cout << rows.size() << " row(s)\n\n"; // Output total row count and trailing blank line
    }

private:
    void printBorder(const std::vector<size_t> &widths) const
    {
        std::cout << '+';                                // Left corner junction
        for (size_t w : widths)                          // Iterate over column widths
            std::cout << std::string(w + 2, '-') << '+'; // Draw dashes plus 2 padding spaces per column
        std::cout << '\n';                               // Terminate border line
    }

    void printRow(const std::vector<std::string> &cells, const std::vector<size_t> &widths) const
    {
        std::cout << '|';                                              // Left table border
        for (size_t i = 0; i < cells.size(); ++i)                      // Iterate across each cell in row
            std::cout << ' ' << cells[i]                               // Print leading space and cell text
                      << std::string(widths[i] - cells[i].size(), ' ') // Right-pad cell to full column width
                      << " |";                                         // Print trailing space and column divider
        std::cout << '\n';                                             // Terminate row line
    }
};

// ===========================================================================
// CsvLoader: Parses local CSV files, normalizes whitespace, NULLs, and
// M/D/YYYY dates, and batches rows into a single multi-row INSERT executed
// through MySQLFacade::sqlCommand().
// [Baseline from Anthropic Claude; improved by Jagannath Nair to batch
//  all rows per CSV into a single multi-row INSERT statement]
// ===========================================================================
class CsvLoader
{
public:
    explicit CsvLoader(MySQLFacade &db) : db_(db) {} // Store reference to MySQLFacade

    void load(const std::string &fileName, const std::string &table) const
    {
        std::ifstream file(fileName); // Open CSV file for reading
        if (!file)                    // Verify file opened successfully
            throw std::runtime_error("Cannot open CSV file: " + fileName);

        std::string line;              // Line buffer for reading CSV text
        if (!std::getline(file, line)) // Read header line containing column names
            throw std::runtime_error("CSV file is empty: " + fileName);
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) // Strip UTF-8 Byte Order Mark if present
            line.erase(0, 3);

        const std::vector<std::string> headers = split(line); // Parse column names from header row
        std::ostringstream sqlStream;                         // Stream to assemble batched INSERT command
        sqlStream << "INSERT INTO " << table << " (";         // Begin INSERT header clause
        for (size_t i = 0; i < headers.size(); ++i)
            sqlStream << (i == 0 ? "" : ", ") << headers[i]; // Append comma-separated column names
        sqlStream << ") VALUES ";                             // Transition to VALUES tuple list

        size_t rowCount = 0; // Count valid data rows parsed from file
        while (std::getline(file, line))
        {
            if (line.find_first_not_of(" \t\r,") == std::string::npos)
                continue; // Skip blank or trailing comma-only lines

            const std::vector<std::string> fields = split(line); // Parse fields from current data line
            if (fields.size() != headers.size())                 // Validate column count matches header
                throw std::runtime_error("Column count mismatch in " + fileName + ": " + line);

            if (rowCount > 0)
                sqlStream << ", "; // Separate consecutive value tuples with a comma
            sqlStream << "(";      // Open tuple for current row
            for (size_t i = 0; i < fields.size(); ++i)
                sqlStream << (i == 0 ? "" : ", ") << toSql(fields[i]); // Format and append SQL literal
            sqlStream << ")";                                          // Close tuple for current row
            ++rowCount;                                                // Increment parsed row counter
        }

        if (rowCount > 0)
            db_.sqlCommand(sqlStream.str()); // Execute single batched INSERT via MySQLFacade
    }

private:
    MySQLFacade &db_; // Reference to Facade used for executing batched INSERT

    // Trims leading and trailing spaces, tabs, and carriage returns (\r).
    static std::string trim(const std::string &text)
    {
        const size_t first = text.find_first_not_of(" \t\r"); // Locate first non-whitespace character
        if (first == std::string::npos)                       // Return empty string if cell is all whitespace
            return "";
        const size_t last = text.find_last_not_of(" \t\r"); // Locate last non-whitespace character
        return text.substr(first, last - first + 1);        // Extract trimmed substring
    }

    // Splits one CSV row by commas while respecting single- and double-quoted strings.
    static std::vector<std::string> split(const std::string &line)
    {
        std::vector<std::string> fields; // Accumulates parsed field strings
        std::string field;               // Buffer for current field
        char quote = '\0';               // Active quote delimiter ('\0' when unquoted)

        for (size_t i = 0; i < line.size(); ++i)
        {
            const char ch = line[i]; // Inspect current character
            if (quote != '\0')
            {
                if (ch != quote)
                    field += ch; // Append character inside quoted section
                else if (i + 1 < line.size() && line[i + 1] == quote)
                    field += line[++i]; // Unescape doubled quote character
                else
                    quote = '\0'; // Exit quoted section
            }
            else if ((ch == '"' || ch == '\'') && trim(field).empty())
            {
                quote = ch;    // Enter quoted field and record delimiter
                field.clear(); // Discard whitespace preceding opening quote
            }
            else if (ch == ',')
            {
                fields.push_back(trim(field)); // Finalize field at comma separator
                field.clear();                 // Reset buffer for next field
            }
            else
                field += ch; // Append unquoted character
        }
        if (quote != '\0') // Detect unclosed quote at end of line
            throw std::runtime_error("Unclosed quote in CSV line: " + line);
        fields.push_back(trim(field)); // Finalize trailing field after last comma
        return fields;                 // Return all parsed fields
    }

    // Converts US slash-formatted dates (M/D/YYYY) into ISO format (YYYY-MM-DD) for MySQL DATE columns.
    static std::string fixDate(const std::string &text)
    {
        const size_t a = text.find('/');                                       // Position of first slash
        const size_t b = (a == std::string::npos) ? a : text.find('/', a + 1); // Position of second slash
        if (b == std::string::npos || text.find_first_not_of("0123456789/") != std::string::npos)
            return text; // Return unchanged if not strictly digits and two slashes
        const std::string month = text.substr(0, a);           // Extract month digits
        const std::string day = text.substr(a + 1, b - a - 1); // Extract day digits
        const std::string year = text.substr(b + 1);           // Extract year digits
        if (month.empty() || month.size() > 2 || day.empty() || day.size() > 2 || year.size() != 4)
            return text; // Leave malformed dates untouched so MySQL reports them
        return year + "-" + (month.size() == 1 ? "0" : "") + month + "-" + (day.size() == 1 ? "0" : "") + day;
    }

    // Formats a trimmed CSV cell into either unquoted SQL NULL or an escaped single-quoted literal.
    static std::string toSql(const std::string &value)
    {
        std::string upper = value; // Copy string for uppercase comparison
        for (char &ch : upper)
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (value.empty() || upper == "NULL") // Empty CSV cells and literal "NULL" map to SQL NULL
            return "NULL";

        std::string out = "'"; // Begin SQL string literal
        for (char ch : fixDate(value))
        {
            if (ch == '\'' || ch == '\\') // Escape single quotes and backslashes
                out += ch;
            out += ch; // Append character to literal
        }
        return out + "'"; // Close SQL string literal
    }
};

// ===========================================================================
// SchemaBuilder: Drops existing Assignment 8 tables, recreates them with the
// specified schemas, and loads all five CSV datasets through MySQLFacade.
// [Modified by Jagannath Nair from Yabsira Tamirat's SchemaBuilder]
// ===========================================================================
class SchemaBuilder
{
public:
    explicit SchemaBuilder(MySQLFacade &db) : db_(db) {} // Bind builder to active MySQLFacade

    void build() const
    {
        for (const std::string &sql : statements()) // Execute each DROP and CREATE statement sequentially
            db_.sqlCommand(sql);

        const CsvLoader loader(db_);                  // Instantiate CSV loader bound to Facade
        loader.load("course.csv", "Course");         // Populate Course table from course.csv
        loader.load("enrollment.csv", "Enrollment"); // Populate Enrollment table from enrollment.csv
        loader.load("faculty.csv", "Faculty");       // Populate Faculty table from faculty.csv
        loader.load("offering.csv", "Offering");     // Populate Offering table from offering.csv
        loader.load("student.csv", "Student");       // Populate Student table from student.csv
    }

private:
    MySQLFacade &db_; // Reference to MySQLFacade instance

    static std::vector<std::string> statements()
    {
        return {
            // Drop pre-existing tables so repeated executions start from a clean schema
            "DROP TABLE IF EXISTS Course",
            "DROP TABLE IF EXISTS Enrollment",
            "DROP TABLE IF EXISTS Faculty",
            "DROP TABLE IF EXISTS Offering",
            "DROP TABLE IF EXISTS Student",

            // Create Course table matching Assignment 8 specification
            "CREATE TABLE Course (CourseNo CHAR(6), CrsDesc VARCHAR(50), CrsUnits INTEGER, PRIMARY KEY (CourseNo))",

            // Create Enrollment table matching Assignment 8 specification
            "CREATE TABLE Enrollment (OfferNo INTEGER, StdNo CHAR(11), EnrGrade DECIMAL(3,2), PRIMARY KEY (OfferNo, StdNo))",

            // Create Faculty table matching Assignment 8 specification
            "CREATE TABLE Faculty (FacNo CHAR(11), FacFirstName VARCHAR(30), FacLastName VARCHAR(30), "
            "FacCity VARCHAR(30), FacState CHAR(2), FacDept CHAR(10), FacRank CHAR(4), FacSalary DECIMAL(10,2), "
            "FacSupervisor CHAR(11), FacHireDate DATE, FacZipCode CHAR(10), PRIMARY KEY (FacNo))",

            // Create Offering table matching Assignment 8 specification
            "CREATE TABLE Offering (OfferNo INTEGER, CourseNo CHAR(6), OffTerm CHAR(6), OffYear INTEGER, "
            "OffLocation VARCHAR(30), OffTime VARCHAR(10), FacNo CHAR(11), OffDays CHAR(6) DEFAULT 'MW', PRIMARY KEY (OfferNo))",

            // Create Student table matching Assignment 8 specification
            "CREATE TABLE Student (StdNo CHAR(11), StdFirstName VARCHAR(50), StdLastName VARCHAR(50), "
            "StdCity VARCHAR(50), StdState CHAR(2), StdZip CHAR(10), StdMajor CHAR(6), StdClass CHAR(6), "
            "StdGPA DECIMAL(3,2) DEFAULT 0, PRIMARY KEY (StdNo))"};
    }
};

// ===========================================================================
// Query: Represents one numbered assignment query with an optional data
// modification statement followed by a SELECT statement.
// [Authored by Claude GenAI in Assignment 7; retained by Jagannath Nair]
// ===========================================================================
struct Query
{
    int number;              // Display index (1 through 12)
    std::string description; // English prompt text for the query
    std::string modify;      // Optional INSERT/UPDATE command executed prior to SELECT
    std::string select;      // SELECT statement whose rows are printed
};

// ===========================================================================
// QueryRunner: Iterates over all 12 queries, executes them via MySQLFacade,
// formats the output with TablePrinter, and isolates per-query exceptions.
// [Modified by Jagannath Nair from Yabsira Tamirat's QueryRunner to route
//  all commands through MySQLFacade::sqlCommand]
// ===========================================================================
class QueryRunner
{
public:
    QueryRunner(MySQLFacade &db, const TablePrinter &printer)
        : db_(db), printer_(printer) {} // Store references to Facade and TablePrinter

    void runAll(const std::vector<Query> &queries) const
    {
        for (const Query &q : queries)
        {
            std::cout << q.number << ". " << q.description << '\n'; // Print query header line
            try
            {
                if (!q.modify.empty())                         // Run prerequisite DML statement if present
                    db_.sqlCommand(q.modify);                  // Execute INSERT or UPDATE via Facade
                QueryResult result = db_.sqlCommand(q.select); // Execute SELECT via Facade
                if (result.hasRows())                          // Verify ResultSet is valid before printing
                    printer_.print(result.rows());             // Render formatted result table
            }
            catch (const sql::SQLException &e)
            {
                std::cerr << "  Query " << q.number << " failed: " << e.what()
                          << " (MySQL error " << e.getErrorCode() << ")\n\n"; // Log error and continue remaining queries
            }
        }
    }

private:
    MySQLFacade &db_;             // Reference to MySQLFacade instance
    const TablePrinter &printer_; // Reference to ASCII table formatter
};

// ===========================================================================
// AssignmentQueries: Defines the 12 required SQL queries targeting the
// un-suffixed Assignment 8 tables (Student, Faculty, Course, Offering, Enrollment).
// [Modified by Jagannath Nair from Yabsira Tamirat's AssignmentQueries]
// ===========================================================================
class AssignmentQueries
{
public:
    static std::vector<Query> all()
    {
        return {
            // Query 1: Retrieve all columns for Information Systems (IS) majors
            {1, "Retrieve all student information for those whose major is 'IS' from the Student table.",
             "",
             "SELECT * FROM Student WHERE StdMajor = 'IS'"},

            // Query 2: Group Enrollment rows by student and filter for > 2 courses
            {2, "Retrieve the student numbers (StdNo) of students who have enrolled in more than two courses from the Enrollment table.",
             "",
             "SELECT StdNo FROM Enrollment GROUP BY StdNo HAVING COUNT(*) > 2"},

            // Query 3: Direct date comparison for faculty hired in or before 2010 (>15 yrs as of 2025)
            {3, "List the first and last names of all professors from the Faculty table who have been employed for more than 15 years as of 2025, including those hired in 2010 or earlier.",
             "",
             "SELECT FacFirstName, FacLastName FROM Faculty WHERE FacHireDate <= '2010-12-31'"},

            // Query 4: Distinct course numbers offered during Summer 2020
            {4, "Retrieve all course numbers from the Offering table that were offered in Summer 2020.",
             "",
             "SELECT DISTINCT CourseNo FROM Offering WHERE OffTerm = 'SUMMER' AND OffYear = 2020"},

            // Query 5: Prefix match on ZIP+4 codes starting with 98114
            {5, "List the first and last names of all professors from the Faculty table who live in Zip code 98114.",
             "",
             "SELECT FacFirstName, FacLastName FROM Faculty WHERE FacZipCode LIKE '98114%'"},

            // Query 6: Subquery finding highest GPA strictly below the maximum GPA
            {6, "Retrieve the second-highest GPA from the Student table.",
             "",
             "SELECT MAX(StdGPA) AS SecondHighestGPA FROM Student "
             "WHERE StdGPA < (SELECT MAX(StdGPA) FROM Student)"},

            // Query 7: Inner join matching individuals listed in both Student and Faculty
            {7, "Retrieve the first and last names of individuals who appear in both the Student and Faculty tables.",
             "",
             "SELECT s.StdFirstName AS FirstName, s.StdLastName AS LastName FROM Student s "
             "INNER JOIN Faculty f ON s.StdFirstName = f.FacFirstName AND s.StdLastName = f.FacLastName"},

            // Query 8: Left join preserving students with zero enrollments
            {8, "Retrieve the student number (StdNo), first and last names, and the number of selected courses from the Student and Enrollment tables.",
             "",
             "SELECT s.StdNo, s.StdFirstName, s.StdLastName, COUNT(e.OfferNo) AS NumCourses "
             "FROM Student s LEFT JOIN Enrollment e ON s.StdNo = e.StdNo "
             "GROUP BY s.StdNo, s.StdFirstName, s.StdLastName ORDER BY s.StdNo"},

            // Query 9: Top 3 highest-paid faculty ordered descending by salary
            {9, "Retrieve the first and last names of professors, along with their salaries, for the top three highest-paid professors from the Faculty table.",
             "",
             "SELECT FacFirstName, FacLastName, FacSalary FROM Faculty ORDER BY FacSalary DESC LIMIT 3"},

            // Query 10: Insert new student ALICE SMITH and display updated Student table
            {10, "Insert a junior CS student named ALICE SMITH from TOPEKA, KS, Zip 66610-1234, with student number 888-88-8888 and a GPA of 3.85 into the Student table. Then display the updated table using SELECT * FROM Student.",
             "INSERT INTO Student (StdNo, StdFirstName, StdLastName, StdCity, StdState, StdZip, StdMajor, StdClass, StdGPA) "
             "VALUES ('888-88-8888', 'ALICE', 'SMITH', 'TOPEKA', 'KS', '66610-1234', 'CS', 'JR', 3.85)",
             "SELECT * FROM Student"},

            // Query 11: Anti-join via NOT EXISTS for students without any enrollments
            {11, "Retrieve all student information from the Student table for students who do not have any enrollment records in the Enrollment table.",
             "",
             "SELECT * FROM Student s WHERE NOT EXISTS "
             "(SELECT 1 FROM Enrollment e WHERE e.StdNo = s.StdNo)"},

            // Query 12: Update BOB NORBERT's relocation to Overland Park, KS and display Student table
            {12, "Student BOB NORBERT has moved to Overland Park, Kansas (KS). Update the StdCity and StdZip fields in the Student table to reflect this change, and then display the updated table using SELECT * FROM Student.",
             "UPDATE Student SET StdCity = 'OVERLAND PARK', StdState = 'KS', StdZip = '66210' "
             "WHERE StdFirstName = 'BOB' AND StdLastName = 'NORBERT'",
             "SELECT * FROM Student"}};
    }
};

// ===========================================================================
// Application: Coordinates credential prompting, Facade initialization,
// schema/CSV setup, and query execution with top-level error handling.
// [Modified by Jagannath Nair from Yabsira Tamirat's Application class]
// ===========================================================================
class Application
{
public:
    int run()
    {
        try
        {
            DbConfig config;                                           // Load EECS MySQL host and account 348f26_j339s372
            std::string password = PasswordPrompt().ask();             // Prompt user for MySQL password without echo
            MySQLFacade db(config, password);                          // Initialize MySQLFacade connection
            SchemaBuilder(db).build();                                 // Create tables and load CSV datasets
            TablePrinter printer;                                      // Instantiate ASCII table formatter
            QueryRunner(db, printer).runAll(AssignmentQueries::all()); // Execute and print all 12 queries
            return 0;                                                  // Exit cleanly with status 0
        }
        catch (const sql::SQLException &e)
        {
            std::cerr << "Database error: " << e.what()
                      << " (MySQL error " << e.getErrorCode()
                      << ", SQLState " << e.getSQLState() << ")\n"; // Report connection or DDL failure
            return 1;                                               // Return non-zero error status
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error: " << e.what() << '\n'; // Report CSV file or runtime error
            return 1;                                   // Return non-zero error status
        }
    }
};

// ===========================================================================
// main: Entry point delegating execution to Application::run().
// [Authored by Claude GenAI in Assignment 7; retained by Jagannath Nair]
// ===========================================================================
int main()
{
    return Application().run(); // Run application and propagate exit status
}
